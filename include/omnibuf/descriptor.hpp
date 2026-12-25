#pragma once

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "omnibuf/decoder.hpp"
#include "omnibuf/encoder.hpp"
#include "omnibuf/field0.hpp"
#include "omnibuf/struct_codec.hpp"
#include "omnibuf/utf8.hpp"
#include "omnibuf/varint.hpp"

namespace omnibuf::proto {

// Standard google.protobuf.FieldDescriptorProto.Type numbers (1..18).
enum class FieldType : uint32_t {
  Unknown = 0,
  Double = 1,
  Float = 2,
  Int64 = 3,
  Uint64 = 4,
  Int32 = 5,
  Fixed64 = 6,
  Fixed32 = 7,
  Bool = 8,
  String = 9,
  Group = 10,
  Message = 11,
  Bytes = 12,
  Uint32 = 13,
  Enum = 14,
  Sfixed32 = 15,
  Sfixed64 = 16,
  Sint32 = 17,
  Sint64 = 18,
};

enum class FieldLabel : uint32_t {
  Unknown = 0,
  Optional = 1,
  Required = 2,
  Repeated = 3,
};

struct EditionFeatures {
  uint32_t presence = 0;                 // 1=EXPLICIT, 2=IMPLICIT, 3=LEGACY_REQUIRED
  uint32_t enum_type = 0;                // 1=OPEN, 2=CLOSED
  uint32_t repeated_field_encoding = 0;  // 1=PACKED, 2=EXPANDED
  uint32_t utf8 = 0;                     // 2=VERIFY, 3=NONE
  uint32_t message_encoding = 0;         // 1=LENGTH_PREFIXED, 2=DELIMITED
  uint32_t json_format = 0;              // 1=ALLOW, 2=LEGACY_BEST_EFFORT

  [[nodiscard]] EditionFeatures inherit(const EditionFeatures& own) const noexcept {
    return {
        own.presence ? own.presence : presence,
        own.enum_type ? own.enum_type : enum_type,
        own.repeated_field_encoding ? own.repeated_field_encoding : repeated_field_encoding,
        own.utf8 ? own.utf8 : utf8,
        own.message_encoding ? own.message_encoding : message_encoding,
        own.json_format ? own.json_format : json_format,
    };
  }
};

struct FieldDescriptorProto {
  std::string name{};
  std::string extendee{};
  uint32_t number = 0;
  FieldLabel label = FieldLabel::Optional;
  FieldType type = FieldType::Unknown;
  bool has_type = false;
  std::string type_name{};
  std::string default_value{};
  std::string json_name{};
  std::optional<uint32_t> oneof_index{};
  bool proto3_optional = false;
  EditionFeatures features{};
};

struct EnumValueDescriptorProto {
  std::string name{};
  int32_t number = 0;
};

struct EnumDescriptorProto {
  std::string name{};
  std::vector<EnumValueDescriptorProto> values{};
  EditionFeatures features{};
  bool is_closed = false;
};

struct OneofDescriptorProto {
  std::string name{};
  EditionFeatures features{};
};

struct DescriptorProto {
  std::string name{};
  std::vector<FieldDescriptorProto> fields{};
  std::vector<DescriptorProto> nested_types{};
  std::vector<EnumDescriptorProto> enum_types{};
  std::vector<OneofDescriptorProto> oneof_decls{};
  bool map_entry = false;
  bool has_extensions = false;
  EditionFeatures features{};
};

struct FileDescriptorProto {
  std::string name{};
  std::string package{};
  std::vector<std::string> dependencies{};
  std::vector<DescriptorProto> message_types{};
  std::vector<EnumDescriptorProto> enum_types{};
  std::string syntax{};
  bool has_extensions = false;
  EditionFeatures features{};
  uint32_t edition = 0;
};

struct FileDescriptorSet {
  std::vector<FileDescriptorProto> files{};
};

struct CodeGeneratorRequest {
  std::vector<std::string> files_to_generate{};
  std::string parameter{};
  std::vector<FileDescriptorProto> proto_files{};
};

struct GeneratedFile {
  std::string name{};
  std::string content{};
};

namespace detail {

struct PbVarint {
  uint64_t val = 0;
  size_t next_pos = 0;
};

[[nodiscard]] inline Result<PbVarint> read_pb_varint(std::span<const uint8_t> b, size_t pos) {
  uint64_t result = 0;
  uint32_t shift = 0;
  while (pos < b.size()) {
    if (shift >= 64) return Error{"omnibuf::proto: protobuf varint overflow"};
    const uint8_t byte = b[pos++];
    if (shift == 63 && byte > 1) return Error{"omnibuf::proto: protobuf varint overflow"};
    result |= static_cast<uint64_t>(byte & 0x7Fu) << shift;
    if ((byte & 0x80u) == 0) return PbVarint{result, pos};
    shift += 7;
  }
  return Error{"omnibuf::proto: unexpected EOF in protobuf varint"};
}

[[nodiscard]] inline Result<SliceResult> read_pb_bytes(std::span<const uint8_t> b, size_t pos) {
  auto len_res = read_pb_varint(b, pos);
  if (!len_res) return Error{len_res.error()};
  const uint64_t len = len_res.value().val;
  const size_t p2 = len_res.value().next_pos;
  if (len > static_cast<uint64_t>(b.size() - p2)) {
    return Error{"omnibuf::proto: truncated protobuf length-delimited field"};
  }
  const size_t n = static_cast<size_t>(len);
  return SliceResult{b.subspan(p2, n), p2 + n};
}

[[nodiscard]] inline Result<size_t> skip_pb_field(std::span<const uint8_t> b,
                                                  size_t pos,
                                                  uint32_t wt) {
  switch (wt) {
    case 0: {
      auto r = read_pb_varint(b, pos);
      if (!r) return Error{r.error()};
      return r.value().next_pos;
    }
    case 1:
      if (b.size() - pos < 8) return Error{"omnibuf::proto: truncated 64-bit protobuf field"};
      return pos + 8;
    case 2: {
      auto r = read_pb_bytes(b, pos);
      if (!r) return Error{r.error()};
      return r.value().next_pos;
    }
    case 5:
      if (b.size() - pos < 4) return Error{"omnibuf::proto: truncated 32-bit protobuf field"};
      return pos + 4;
    default:
      return Error{"omnibuf::proto: unsupported protobuf wire type"};
  }
}

inline void write_pb_varint(std::vector<uint8_t>& out, uint64_t v) {
  while (v >= 0x80u) {
    out.push_back(static_cast<uint8_t>((v & 0x7Fu) | 0x80u));
    v >>= 7;
  }
  out.push_back(static_cast<uint8_t>(v));
}

inline void write_pb_string_field(std::vector<uint8_t>& out,
                                  uint32_t field_num,
                                  std::string_view s) {
  write_pb_varint(out, (static_cast<uint64_t>(field_num) << 3) | 2u);
  write_pb_varint(out, s.size());
  out.insert(out.end(), s.begin(), s.end());
}

[[nodiscard]] inline bool is_protobuf_option_extendee(std::string_view extendee) noexcept {
  if (!extendee.empty() && extendee.front() == '.') {
    extendee.remove_prefix(1);
  }
  return extendee == "google.protobuf.FileOptions" ||
         extendee == "google.protobuf.MessageOptions" ||
         extendee == "google.protobuf.FieldOptions" ||
         extendee == "google.protobuf.OneofOptions" ||
         extendee == "google.protobuf.EnumOptions" ||
         extendee == "google.protobuf.EnumValueOptions" ||
         extendee == "google.protobuf.ExtensionRangeOptions" ||
         extendee == "google.protobuf.ServiceOptions" ||
         extendee == "google.protobuf.MethodOptions" ||
         extendee == "google.protobuf.FeatureSet";
}

[[nodiscard]] inline Result<EditionFeatures> parse_features(std::span<const uint8_t> b,
                                                            uint32_t option) {
  EditionFeatures out;
  size_t pos = 0;
  while (pos < b.size()) {
    auto tag = read_pb_varint(b, pos);
    if (!tag) return Error{tag.error()};
    pos = tag.value().next_pos;
    if ((tag.value().val >> 3) == option && (tag.value().val & 7) == 2) {
      auto sub = read_pb_bytes(b, pos);
      if (!sub) return Error{sub.error()};
      pos = sub.value().next_pos;
      auto data = sub.value().slice;
      size_t fp = 0;
      while (fp < data.size()) {
        auto ft = read_pb_varint(data, fp);
        if (!ft) return Error{ft.error()};
        fp = ft.value().next_pos;
        if ((ft.value().val & 7) == 0) {
          auto value = read_pb_varint(data, fp);
          if (!value) return Error{value.error()};
          fp = value.value().next_pos;
          const auto v = static_cast<uint32_t>(value.value().val);
          switch (ft.value().val >> 3) {
            case 1:
              out.presence = v;
              break;
            case 2:
              out.enum_type = v;
              break;
            case 3:
              out.repeated_field_encoding = v;
              break;
            case 4:
              out.utf8 = v;
              break;
            case 5:
              out.message_encoding = v;
              break;
            case 6:
              out.json_format = v;
              break;
            default:
              break;
          }
        } else {
          auto skip = skip_pb_field(data, fp, static_cast<uint32_t>(ft.value().val & 7));
          if (!skip) return Error{skip.error()};
          fp = skip.value();
        }
      }
    } else {
      auto skip = skip_pb_field(b, pos, static_cast<uint32_t>(tag.value().val & 7));
      if (!skip) return Error{skip.error()};
      pos = skip.value();
    }
  }
  return out;
}

[[nodiscard]] inline Result<FieldDescriptorProto> parse_field_descriptor(
    std::span<const uint8_t> b) {
  FieldDescriptorProto out;
  size_t pos = 0;
  while (pos < b.size()) {
    auto tag_res = read_pb_varint(b, pos);
    if (!tag_res) return Error{tag_res.error()};
    pos = tag_res.value().next_pos;
    const uint32_t fnum = static_cast<uint32_t>(tag_res.value().val >> 3);
    const uint32_t wt = static_cast<uint32_t>(tag_res.value().val & 7u);
    if (wt == 2 && fnum == 8) {
      auto sub = read_pb_bytes(b, pos);
      if (!sub) return Error{sub.error()};
      pos = sub.value().next_pos;
      auto features = parse_features(sub.value().slice, 21);
      if (!features) return Error{features.error()};
      out.features = out.features.inherit(features.value());
      continue;
    }
    if (wt == 2 && (fnum == 1 || fnum == 2 || fnum == 6 || fnum == 7 || fnum == 10)) {
      auto s_res = read_pb_bytes(b, pos);
      if (!s_res) return Error{s_res.error()};
      pos = s_res.value().next_pos;
      const auto sp = s_res.value().slice;
      std::string str(reinterpret_cast<const char*>(sp.data()), sp.size());
      if (fnum == 1) out.name = std::move(str);
      else if (fnum == 2) out.extendee = std::move(str);
      else if (fnum == 6) out.type_name = std::move(str);
      else if (fnum == 7) out.default_value = std::move(str);
      else out.json_name = std::move(str);
    } else if (wt == 0 && (fnum == 3 || fnum == 4 || fnum == 5 || fnum == 9 || fnum == 17)) {
      auto v_res = read_pb_varint(b, pos);
      if (!v_res) return Error{v_res.error()};
      pos = v_res.value().next_pos;
      const uint64_t val = v_res.value().val;
      if (fnum == 3) {
        out.number = static_cast<uint32_t>(val);
      } else if (fnum == 4) {
        if (val < 1 || val > 3) {
          return Error{"omnibuf::proto: unknown FieldDescriptorProto.Label value"};
        }
        out.label = static_cast<FieldLabel>(val);
      } else if (fnum == 5) {
        if (val < 1 || val > 18) {
          return Error{"omnibuf::proto: unknown FieldDescriptorProto.Type value"};
        }
        out.type = static_cast<FieldType>(val);
        out.has_type = true;
      } else if (fnum == 9) {
        out.oneof_index = static_cast<uint32_t>(val);
      } else {
        out.proto3_optional = (val != 0);
      }
    } else {
      auto sk = skip_pb_field(b, pos, wt);
      if (!sk) return Error{sk.error()};
      pos = sk.value();
    }
  }
  return out;
}

[[nodiscard]] inline Result<EnumDescriptorProto> parse_enum_descriptor(
    std::span<const uint8_t> b) {
  EnumDescriptorProto out;
  size_t pos = 0;
  while (pos < b.size()) {
    auto tag_res = read_pb_varint(b, pos);
    if (!tag_res) return Error{tag_res.error()};
    pos = tag_res.value().next_pos;
    const uint32_t fnum = static_cast<uint32_t>(tag_res.value().val >> 3);
    const uint32_t wt = static_cast<uint32_t>(tag_res.value().val & 7u);
    if (wt == 2 && fnum == 3) {
      auto sub = read_pb_bytes(b, pos);
      if (!sub) return Error{sub.error()};
      pos = sub.value().next_pos;
      auto features = parse_features(sub.value().slice, 7);
      if (!features) return Error{features.error()};
      out.features = out.features.inherit(features.value());
      continue;
    }
    if (wt == 2 && fnum == 1) {
      auto s_res = read_pb_bytes(b, pos);
      if (!s_res) return Error{s_res.error()};
      pos = s_res.value().next_pos;
      const auto sp = s_res.value().slice;
      out.name.assign(reinterpret_cast<const char*>(sp.data()), sp.size());
    } else if (wt == 2 && fnum == 2) {
      auto s_res = read_pb_bytes(b, pos);
      if (!s_res) return Error{s_res.error()};
      pos = s_res.value().next_pos;
      const auto sub = s_res.value().slice;
      EnumValueDescriptorProto ev;
      size_t p2 = 0;
      while (p2 < sub.size()) {
        auto t2 = read_pb_varint(sub, p2);
        if (!t2) return Error{t2.error()};
        p2 = t2.value().next_pos;
        const uint32_t fn2 = static_cast<uint32_t>(t2.value().val >> 3);
        const uint32_t wt2 = static_cast<uint32_t>(t2.value().val & 7u);
        if (wt2 == 2 && fn2 == 1) {
          auto sr = read_pb_bytes(sub, p2);
          if (!sr) return Error{sr.error()};
          p2 = sr.value().next_pos;
          ev.name.assign(reinterpret_cast<const char*>(sr.value().slice.data()),
                         sr.value().slice.size());
        } else if (wt2 == 0 && fn2 == 2) {
          auto vr = read_pb_varint(sub, p2);
          if (!vr) return Error{vr.error()};
          p2 = vr.value().next_pos;
          ev.number = static_cast<int32_t>(static_cast<uint32_t>(vr.value().val));
        } else {
          auto sk = skip_pb_field(sub, p2, wt2);
          if (!sk) return Error{sk.error()};
          p2 = sk.value();
        }
      }
      out.values.push_back(std::move(ev));
    } else {
      auto sk = skip_pb_field(b, pos, wt);
      if (!sk) return Error{sk.error()};
      pos = sk.value();
    }
  }
  return out;
}

[[nodiscard]] inline Result<DescriptorProto> parse_descriptor_proto(std::span<const uint8_t> b,
                                                                    int depth = 0) {
  if (depth > MAX_CONTAINER_DEPTH) {
    return Error{"omnibuf::proto: descriptor nesting depth exceeds MAX_CONTAINER_DEPTH"};
  }
  DescriptorProto out;
  size_t pos = 0;
  while (pos < b.size()) {
    auto tag_res = read_pb_varint(b, pos);
    if (!tag_res) return Error{tag_res.error()};
    pos = tag_res.value().next_pos;
    const uint32_t fnum = static_cast<uint32_t>(tag_res.value().val >> 3);
    const uint32_t wt = static_cast<uint32_t>(tag_res.value().val & 7u);
    if (wt == 2 && (fnum == 1 || fnum == 2 || fnum == 3 || fnum == 4 || fnum == 7 || fnum == 8)) {
      auto s_res = read_pb_bytes(b, pos);
      if (!s_res) return Error{s_res.error()};
      pos = s_res.value().next_pos;
      const auto sp = s_res.value().slice;
      if (fnum == 1) {
        out.name.assign(reinterpret_cast<const char*>(sp.data()), sp.size());
      } else if (fnum == 2) {
        auto fd = parse_field_descriptor(sp);
        if (!fd) return Error{fd.error()};
        out.fields.push_back(std::move(fd.value()));
      } else if (fnum == 3) {
        auto nd = parse_descriptor_proto(sp, depth + 1);
        if (!nd) return Error{nd.error()};
        out.nested_types.push_back(std::move(nd.value()));
      } else if (fnum == 4) {
        auto ed = parse_enum_descriptor(sp);
        if (!ed) return Error{ed.error()};
        out.enum_types.push_back(std::move(ed.value()));
      } else if (fnum == 7) {
        auto features = parse_features(sp, 12);
        if (!features) return Error{features.error()};
        out.features = out.features.inherit(features.value());
        // MessageOptions: field #7 is bool map_entry
        size_t op = 0;
        while (op < sp.size()) {
          auto ot = read_pb_varint(sp, op);
          if (!ot) return Error{ot.error()};
          op = ot.value().next_pos;
          const uint32_t ofn = static_cast<uint32_t>(ot.value().val >> 3);
          const uint32_t owt = static_cast<uint32_t>(ot.value().val & 7u);
          if (owt == 0 && ofn == 7) {
            auto ov = read_pb_varint(sp, op);
            if (!ov) return Error{ov.error()};
            op = ov.value().next_pos;
            out.map_entry = (ov.value().val != 0);
          } else {
            auto osk = skip_pb_field(sp, op, owt);
            if (!osk) return Error{osk.error()};
            op = osk.value();
          }
        }
      } else if (fnum == 8) {
        OneofDescriptorProto od;
        size_t op = 0;
        while (op < sp.size()) {
          auto ot = read_pb_varint(sp, op);
          if (!ot) return Error{ot.error()};
          op = ot.value().next_pos;
          const uint32_t ofn = static_cast<uint32_t>(ot.value().val >> 3);
          const uint32_t owt = static_cast<uint32_t>(ot.value().val & 7u);
          if (owt == 2 && ofn == 2) {
            auto sub = read_pb_bytes(sp, op);
            if (!sub) return Error{sub.error()};
            op = sub.value().next_pos;
            auto features = parse_features(sub.value().slice, 1);
            if (!features) return Error{features.error()};
            od.features = od.features.inherit(features.value());
          } else if (owt == 2 && ofn == 1) {
            auto os = read_pb_bytes(sp, op);
            if (!os) return Error{os.error()};
            op = os.value().next_pos;
            od.name.assign(reinterpret_cast<const char*>(os.value().slice.data()),
                           os.value().slice.size());
          } else {
            auto osk = skip_pb_field(sp, op, owt);
            if (!osk) return Error{osk.error()};
            op = osk.value();
          }
        }
        out.oneof_decls.push_back(std::move(od));
      }
    } else if (wt == 2 && fnum == 6) {
      auto s_res = read_pb_bytes(b, pos);
      if (!s_res) return Error{s_res.error()};
      pos = s_res.value().next_pos;
      auto ext_fd = parse_field_descriptor(s_res.value().slice);
      if (!ext_fd) return Error{ext_fd.error()};
      if (!is_protobuf_option_extendee(ext_fd.value().extendee)) {
        out.has_extensions = true;
      }
    } else {
      if (fnum == 5 || fnum == 6) {
        out.has_extensions = true;
      }
      auto sk = skip_pb_field(b, pos, wt);
      if (!sk) return Error{sk.error()};
      pos = sk.value();
    }
  }
  return out;
}

}  // namespace detail

using ScalarValue = std::variant<bool,
                                 uint32_t,
                                 uint64_t,
                                 int32_t,
                                 int64_t,
                                 float,
                                 double,
                                 std::string,
                                 std::vector<uint8_t>>;

[[nodiscard]] inline std::string_view trim_proto_leading_dot(std::string_view s) noexcept {
  if (!s.empty() && s.front() == '.') {
    s.remove_prefix(1);
  }
  return s;
}

[[nodiscard]] inline Result<std::vector<uint8_t>> unescape_proto_bytes_default(
    std::string_view src) {
  std::vector<uint8_t> out;
  out.reserve(src.size());
  size_t i = 0;
  while (i < src.size()) {
    if (src[i] != '\\') {
      out.push_back(static_cast<uint8_t>(src[i]));
      ++i;
      continue;
    }
    ++i;
    if (i >= src.size()) {
      return Error{"omnibuf::proto: truncated escape in bytes default value"};
    }
    const char c = src[i];
    switch (c) {
      case 'a':
        out.push_back(0x07u);
        ++i;
        break;
      case 'b':
        out.push_back(0x08u);
        ++i;
        break;
      case 'f':
        out.push_back(0x0Cu);
        ++i;
        break;
      case 'n':
        out.push_back(0x0Au);
        ++i;
        break;
      case 'r':
        out.push_back(0x0Du);
        ++i;
        break;
      case 't':
        out.push_back(0x09u);
        ++i;
        break;
      case 'v':
        out.push_back(0x0Bu);
        ++i;
        break;
      case '\\':
        out.push_back(static_cast<uint8_t>('\\'));
        ++i;
        break;
      case '\'':
        out.push_back(static_cast<uint8_t>('\''));
        ++i;
        break;
      case '"':
        out.push_back(static_cast<uint8_t>('"'));
        ++i;
        break;
      case '?':
        out.push_back(static_cast<uint8_t>('?'));
        ++i;
        break;
      case '0':
      case '1':
      case '2':
      case '3':
      case '4':
      case '5':
      case '6':
      case '7': {
        uint32_t val = 0;
        size_t digits = 0;
        while (digits < 3 && i < src.size() && src[i] >= '0' && src[i] <= '7') {
          val = (val << 3) | static_cast<uint32_t>(src[i] - '0');
          ++i;
          ++digits;
        }
        if (val > 0xFFu) {
          return Error{"omnibuf::proto: octal escape out of byte range in bytes default value"};
        }
        out.push_back(static_cast<uint8_t>(val));
        break;
      }
      case 'x':
      case 'X': {
        ++i;
        uint32_t val = 0;
        size_t digits = 0;
        while (digits < 2 && i < src.size()) {
          const char hc = src[i];
          uint32_t d = 0;
          if (hc >= '0' && hc <= '9') {
            d = static_cast<uint32_t>(hc - '0');
          } else if (hc >= 'a' && hc <= 'f') {
            d = static_cast<uint32_t>(hc - 'a' + 10);
          } else if (hc >= 'A' && hc <= 'F') {
            d = static_cast<uint32_t>(hc - 'A' + 10);
          } else {
            break;
          }
          val = (val << 4) | d;
          ++i;
          ++digits;
        }
        if (digits == 0) {
          return Error{"omnibuf::proto: invalid hex escape in bytes default value"};
        }
        out.push_back(static_cast<uint8_t>(val));
        break;
      }
      default:
        return Error{"omnibuf::proto: unsupported escape sequence in bytes default value"};
    }
  }
  return out;
}

namespace detail {

template <typename IntT>
[[nodiscard]] inline Result<IntT> parse_int_default(std::string_view sv) {
  if (sv.empty()) {
    return IntT{0};
  }
  if (sv.front() == '+') {
    sv.remove_prefix(1);
    if (sv.empty() || sv.front() == '-' || sv.front() == '+') {
      return Error{"omnibuf::proto: invalid integer default value"};
    }
  }
  IntT val = 0;
  const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val, 10);
  if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
    return Error{"omnibuf::proto: invalid or out-of-range integer default value"};
  }
  return val;
}

[[nodiscard]] inline bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    const unsigned char ca = static_cast<unsigned char>(a[i]);
    const unsigned char cb = static_cast<unsigned char>(b[i]);
    if (std::tolower(ca) != std::tolower(cb)) return false;
  }
  return true;
}

template <typename FloatT>
[[nodiscard]] inline Result<FloatT> parse_float_default(std::string_view sv) {
  if (sv.empty()) {
    return FloatT{0};
  }
  for (char c : sv) {
    if (std::isspace(static_cast<unsigned char>(c))) {
      return Error{"omnibuf::proto: invalid whitespace in float default value"};
    }
  }
  if (iequals_ascii(sv, "inf") || iequals_ascii(sv, "+inf") || iequals_ascii(sv, "infinity") ||
      iequals_ascii(sv, "+infinity")) {
    return std::numeric_limits<FloatT>::infinity();
  }
  if (iequals_ascii(sv, "-inf") || iequals_ascii(sv, "-infinity")) {
    return -std::numeric_limits<FloatT>::infinity();
  }
  if (iequals_ascii(sv, "nan") || iequals_ascii(sv, "+nan")) {
    return std::numeric_limits<FloatT>::quiet_NaN();
  }
  if (iequals_ascii(sv, "-nan")) {
    return std::copysign(std::numeric_limits<FloatT>::quiet_NaN(), FloatT{-1});
  }
  if (sv.back() == 'f' || sv.back() == 'F') {
    sv.remove_suffix(1);
  }
  if (sv.empty()) {
    return Error{"omnibuf::proto: invalid float default value"};
  }
  for (char c : sv) {
    if (c == 'x' || c == 'X') {
      return Error{"omnibuf::proto: hex float default values are not supported"};
    }
  }
  std::string tmp(sv);
  char* end = nullptr;
  errno = 0;
  FloatT val{};
  if constexpr (std::is_same_v<FloatT, float>) {
    val = std::strtof(tmp.c_str(), &end);
  } else {
    val = std::strtod(tmp.c_str(), &end);
  }
  if (end != tmp.c_str() + tmp.size()) {
    return Error{"omnibuf::proto: invalid float default value"};
  }
  if (errno == ERANGE && std::isinf(val)) {
    return Error{"omnibuf::proto: float default value out of range"};
  }
  if (val == FloatT{0} && tmp.front() == '-') {
    val = std::copysign(FloatT{0}, FloatT{-1});
  }
  return val;
}

}  // namespace detail

[[nodiscard]] inline Result<ScalarValue> parse_scalar_default(
    const FieldDescriptorProto& f,
    const EnumDescriptorProto* enum_desc = nullptr) {
  switch (f.type) {
    case FieldType::Bool:
      if (f.default_value.empty() || f.default_value == "false") {
        return ScalarValue{false};
      }
      if (f.default_value == "true") {
        return ScalarValue{true};
      }
      return Error{"omnibuf::proto: invalid bool default value"};
    case FieldType::Int32:
    case FieldType::Sint32:
    case FieldType::Sfixed32: {
      auto r = detail::parse_int_default<int32_t>(f.default_value);
      if (!r) return Error{r.error()};
      return ScalarValue{r.value()};
    }
    case FieldType::Int64:
    case FieldType::Sint64:
    case FieldType::Sfixed64: {
      auto r = detail::parse_int_default<int64_t>(f.default_value);
      if (!r) return Error{r.error()};
      return ScalarValue{r.value()};
    }
    case FieldType::Uint32:
    case FieldType::Fixed32: {
      auto r = detail::parse_int_default<uint32_t>(f.default_value);
      if (!r) return Error{r.error()};
      return ScalarValue{r.value()};
    }
    case FieldType::Uint64:
    case FieldType::Fixed64: {
      auto r = detail::parse_int_default<uint64_t>(f.default_value);
      if (!r) return Error{r.error()};
      return ScalarValue{r.value()};
    }
    case FieldType::Float: {
      auto r = detail::parse_float_default<float>(f.default_value);
      if (!r) return Error{r.error()};
      return ScalarValue{r.value()};
    }
    case FieldType::Double: {
      auto r = detail::parse_float_default<double>(f.default_value);
      if (!r) return Error{r.error()};
      return ScalarValue{r.value()};
    }
    case FieldType::String: {
      if (!is_valid_utf8(f.default_value)) {
        return Error{"omnibuf::proto: string default value contains invalid UTF-8"};
      }
      return ScalarValue{f.default_value};
    }
    case FieldType::Bytes: {
      auto r = unescape_proto_bytes_default(f.default_value);
      if (!r) return Error{r.error()};
      return ScalarValue{std::move(r.value())};
    }
    case FieldType::Enum: {
      if (f.default_value.empty()) {
        if (enum_desc != nullptr && enum_desc->is_closed && !enum_desc->values.empty()) {
          return ScalarValue{enum_desc->values.front().number};
        }
        return ScalarValue{int32_t{0}};
      }
      if (enum_desc != nullptr) {
        for (const auto& ev : enum_desc->values) {
          if (ev.name == f.default_value) {
            return ScalarValue{ev.number};
          }
        }
      }
      auto num_r = detail::parse_int_default<int32_t>(f.default_value);
      if (num_r) {
        return ScalarValue{num_r.value()};
      }
      return Error{"omnibuf::proto: unknown enum default value: " + f.default_value};
    }
    default:
      return Error{"omnibuf::proto: default values are not supported for non-scalar fields"};
  }
}

[[nodiscard]] inline bool is_zero_float_default(std::string_view sv) noexcept {
  if (sv.empty()) return true;
  if (sv.back() == 'f' || sv.back() == 'F') {
    sv.remove_suffix(1);
  }
  if (sv.empty()) return false;
  if (sv.front() == '-') return false;
  for (char c : sv) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (std::isspace(uc) || c == 'x' || c == 'X') return false;
  }
  std::string tmp(sv);
  char* end = nullptr;
  errno = 0;
  const double v = std::strtod(tmp.c_str(), &end);
  if (errno != 0 || end != tmp.c_str() + tmp.size()) return false;
  return v == 0.0 && !std::signbit(v);
}

[[nodiscard]] inline bool is_zero_scalar_default(const FieldDescriptorProto& f) noexcept {
  if (f.default_value.empty()) return true;
  switch (f.type) {
    case FieldType::Bool:
      return f.default_value == "false";
    case FieldType::Int32:
    case FieldType::Int64:
    case FieldType::Uint32:
    case FieldType::Uint64:
    case FieldType::Sint32:
    case FieldType::Sint64:
    case FieldType::Fixed32:
    case FieldType::Fixed64:
    case FieldType::Sfixed32:
    case FieldType::Sfixed64:
      return f.default_value == "0";
    case FieldType::Float:
    case FieldType::Double:
      return is_zero_float_default(f.default_value);
    case FieldType::Enum:
      return f.default_value == "0";
    case FieldType::String:
    case FieldType::Bytes:
    case FieldType::Message:
    default:
      return false;
  }
}

[[nodiscard]] inline bool is_zero_enum_default(std::string_view def_val,
                                               const EnumDescriptorProto* enum_desc) noexcept {
  if (def_val.empty() || def_val == "0") return true;
  if (enum_desc == nullptr) return false;
  for (const auto& ev : enum_desc->values) {
    if (ev.name == def_val) {
      return ev.number == 0;
    }
  }
  return false;
}

namespace detail {

inline void mark_message_enums_closed(DescriptorProto& msg) noexcept {
  for (auto& e : msg.enum_types) {
    e.is_closed = true;
  }
  for (auto& nested : msg.nested_types) {
    mark_message_enums_closed(nested);
  }
}

inline void collect_local_enums(const std::string& prefix,
                                const DescriptorProto& msg,
                                std::unordered_map<std::string, const EnumDescriptorProto*>& out) {
  const std::string full = prefix.empty() ? msg.name : (prefix + "." + msg.name);
  for (const auto& e : msg.enum_types) {
    out[full + "." + e.name] = &e;
  }
  for (const auto& nested : msg.nested_types) {
    collect_local_enums(full, nested, out);
  }
}

inline Result<void> resolve_edition_message_impl(
    DescriptorProto& msg,
    EditionFeatures parent,
    const std::string& scope_prefix,
    const std::unordered_map<std::string, const EnumDescriptorProto*>& local_enums) {
  if (msg.has_extensions) {
    return Error{"omnibuf: editions non-option extensions are not supported"};
  }
  const std::string full = scope_prefix.empty() ? msg.name : (scope_prefix + "." + msg.name);
  const auto features = parent.inherit(msg.features);
  for (auto& e : msg.enum_types) {
    const uint32_t et = features.inherit(e.features).enum_type;
    if (et != 1 && et != 2) {
      return Error{"omnibuf: unsupported editions enum_type"};
    }
    e.is_closed = (et == 2);
  }
  std::unordered_map<std::string, EditionFeatures> map_field_features;
  for (auto& f : msg.fields) {
    if (!f.extendee.empty() && !is_protobuf_option_extendee(f.extendee)) {
      return Error{"omnibuf: editions non-option extensions are not supported"};
    }
    auto resolved = features;
    if (f.oneof_index) {
      if (*f.oneof_index >= msg.oneof_decls.size()) return Error{"omnibuf: invalid oneof index"};
      resolved = resolved.inherit(msg.oneof_decls[*f.oneof_index].features);
    }
    resolved = resolved.inherit(f.features);
    if (f.label == FieldLabel::Required) {
      return Error{"omnibuf: editions LEGACY_REQUIRED is not supported"};
    }
    if (resolved.presence != 1 && resolved.presence != 2) {
      return Error{"omnibuf: editions LEGACY_REQUIRED is not supported"};
    }
    if (resolved.repeated_field_encoding != 1 && resolved.repeated_field_encoding != 2) {
      return Error{"omnibuf: unsupported editions repeated_field_encoding"};
    }
    if (resolved.message_encoding != 1 && resolved.message_encoding != 2) {
      return Error{"omnibuf: unsupported editions message_encoding"};
    }
    if (resolved.json_format != 1 && resolved.json_format != 2) {
      return Error{"omnibuf: unsupported editions json_format"};
    }
    if (f.type == FieldType::String && resolved.utf8 != 2) {
      return Error{"omnibuf: editions UTF-8 NONE is not supported"};
    }
    if (f.type == FieldType::Group) f.type = FieldType::Message;
    if (!f.default_value.empty()) {
      const bool explicit_presence = f.oneof_index.has_value() || resolved.presence == 1;
      if (!explicit_presence || f.label == FieldLabel::Repeated || f.type == FieldType::Message ||
          msg.map_entry) {
        return Error{
            "omnibuf: editions default values are only supported on explicit-presence scalar and enum fields"};
      }
      if (f.type == FieldType::Enum) {
        const std::string target(trim_proto_leading_dot(f.type_name));
        auto it = local_enums.find(target);
        if (it != local_enums.end()) {
          auto def_r = parse_scalar_default(f, it->second);
          if (!def_r) return Error{def_r.error()};
        }
      } else {
        auto def_r = parse_scalar_default(f, nullptr);
        if (!def_r) return Error{def_r.error()};
      }
    }
    if (!f.oneof_index && f.label != FieldLabel::Repeated && !msg.map_entry &&
        f.type != FieldType::Message) {
      f.proto3_optional = (resolved.presence == 1);
    }
    if (f.type == FieldType::Message && !f.type_name.empty()) {
      map_field_features[std::string(trim_proto_leading_dot(f.type_name))] = resolved;
    }
  }
  for (auto& nested : msg.nested_types) {
    EditionFeatures nested_parent = features;
    if (nested.map_entry) {
      const std::string nested_full = full + "." + nested.name;
      auto it = map_field_features.find(nested_full);
      if (it == map_field_features.end()) {
        it = map_field_features.find(nested.name);
      }
      if (it != map_field_features.end()) {
        nested_parent = it->second;
      }
    }
    auto result = resolve_edition_message_impl(nested, nested_parent, full, local_enums);
    if (!result) return result;
  }
  return {};
}

}  // namespace detail

inline Result<void> resolve_edition_message(DescriptorProto& msg, EditionFeatures parent) {
  std::unordered_map<std::string, const EnumDescriptorProto*> local_enums;
  detail::collect_local_enums("", msg, local_enums);
  return detail::resolve_edition_message_impl(msg, parent, "", local_enums);
}

inline Result<void> resolve_edition_file(FileDescriptorProto& file) {
  if (file.syntax != "editions") {
    if (file.edition == 0 && (file.syntax.empty() || file.syntax == "proto2")) {
      for (auto& e : file.enum_types) {
        e.is_closed = true;
      }
      for (auto& msg : file.message_types) {
        detail::mark_message_enums_closed(msg);
      }
    }
    return {};
  }
  if (file.edition != 1000 && file.edition != 1001 && file.edition != 1002) {
    return Error{"omnibuf: unsupported protobuf edition"};
  }
  if (file.has_extensions) {
    return Error{"omnibuf: editions non-option extensions are not supported"};
  }
  // Edition 2023/2024/2026 runtime feature defaults:
  // EXPLICIT(1), OPEN(1), PACKED(1), VERIFY(2), LENGTH_PREFIXED(1), ALLOW(1).
  const auto features = EditionFeatures{1, 1, 1, 2, 1, 1}.inherit(file.features);
  std::unordered_map<std::string, const EnumDescriptorProto*> local_enums;
  for (auto& e : file.enum_types) {
    const uint32_t et = features.inherit(e.features).enum_type;
    if (et != 1 && et != 2) {
      return Error{"omnibuf: unsupported editions enum_type"};
    }
    e.is_closed = (et == 2);
    const std::string full = file.package.empty() ? e.name : (file.package + "." + e.name);
    local_enums[full] = &e;
  }
  for (const auto& msg : file.message_types) {
    detail::collect_local_enums(file.package, msg, local_enums);
  }
  for (auto& msg : file.message_types) {
    auto result = detail::resolve_edition_message_impl(msg, features, file.package, local_enums);
    if (!result) return result;
  }
  file.syntax = "proto3";
  return {};
}

[[nodiscard]] inline Result<FileDescriptorProto> parse_file_descriptor_proto(
    std::span<const uint8_t> b) {
  FileDescriptorProto out;
  size_t pos = 0;
  while (pos < b.size()) {
    auto tag_res = detail::read_pb_varint(b, pos);
    if (!tag_res) return Error{tag_res.error()};
    pos = tag_res.value().next_pos;
    const uint32_t fnum = static_cast<uint32_t>(tag_res.value().val >> 3);
    const uint32_t wt = static_cast<uint32_t>(tag_res.value().val & 7u);
    if (wt == 2 && fnum == 8) {
      auto sub = detail::read_pb_bytes(b, pos);
      if (!sub) return Error{sub.error()};
      pos = sub.value().next_pos;
      auto features = detail::parse_features(sub.value().slice, 50);
      if (!features) return Error{features.error()};
      out.features = out.features.inherit(features.value());
      continue;
    }
    if (wt == 0 && fnum == 14) {
      auto value = detail::read_pb_varint(b, pos);
      if (!value) return Error{value.error()};
      pos = value.value().next_pos;
      out.edition = static_cast<uint32_t>(value.value().val);
      continue;
    }
    if (wt == 2 && (fnum == 1 || fnum == 2 || fnum == 3 || fnum == 4 || fnum == 5 || fnum == 12)) {
      auto s_res = detail::read_pb_bytes(b, pos);
      if (!s_res) return Error{s_res.error()};
      pos = s_res.value().next_pos;
      const auto sp = s_res.value().slice;
      if (fnum == 1) {
        out.name.assign(reinterpret_cast<const char*>(sp.data()), sp.size());
      } else if (fnum == 2) {
        out.package.assign(reinterpret_cast<const char*>(sp.data()), sp.size());
      } else if (fnum == 3) {
        out.dependencies.emplace_back(reinterpret_cast<const char*>(sp.data()), sp.size());
      } else if (fnum == 4) {
        auto md = detail::parse_descriptor_proto(sp, 0);
        if (!md) return Error{md.error()};
        out.message_types.push_back(std::move(md.value()));
      } else if (fnum == 5) {
        auto ed = detail::parse_enum_descriptor(sp);
        if (!ed) return Error{ed.error()};
        out.enum_types.push_back(std::move(ed.value()));
      } else if (fnum == 12) {
        out.syntax.assign(reinterpret_cast<const char*>(sp.data()), sp.size());
      }
    } else if (wt == 2 && fnum == 7) {
      auto s_res = detail::read_pb_bytes(b, pos);
      if (!s_res) return Error{s_res.error()};
      pos = s_res.value().next_pos;
      auto ext_fd = detail::parse_field_descriptor(s_res.value().slice);
      if (!ext_fd) return Error{ext_fd.error()};
      if (!detail::is_protobuf_option_extendee(ext_fd.value().extendee)) {
        out.has_extensions = true;
      }
    } else {
      if (fnum == 7) {
        out.has_extensions = true;
      }
      auto sk = detail::skip_pb_field(b, pos, wt);
      if (!sk) return Error{sk.error()};
      pos = sk.value();
    }
  }
  auto resolved = resolve_edition_file(out);
  if (!resolved) return Error{resolved.error()};
  return out;
}

[[nodiscard]] inline Result<FileDescriptorSet> parse_file_descriptor_set(
    std::span<const uint8_t> buf) {
  FileDescriptorSet fds;
  size_t pos = 0;
  while (pos < buf.size()) {
    auto tag_res = detail::read_pb_varint(buf, pos);
    if (!tag_res) return Error{tag_res.error()};
    pos = tag_res.value().next_pos;
    const uint32_t fnum = static_cast<uint32_t>(tag_res.value().val >> 3);
    const uint32_t wt = static_cast<uint32_t>(tag_res.value().val & 7u);
    if (wt == 2 && fnum == 1) {
      auto s_res = detail::read_pb_bytes(buf, pos);
      if (!s_res) return Error{s_res.error()};
      pos = s_res.value().next_pos;
      auto fd = parse_file_descriptor_proto(s_res.value().slice);
      if (!fd) return Error{fd.error()};
      fds.files.push_back(std::move(fd.value()));
    } else {
      auto sk = detail::skip_pb_field(buf, pos, wt);
      if (!sk) return Error{sk.error()};
      pos = sk.value();
    }
  }
  return fds;
}

[[nodiscard]] inline Result<CodeGeneratorRequest> parse_code_generator_request(
    std::span<const uint8_t> buf) {
  CodeGeneratorRequest req;
  size_t pos = 0;
  while (pos < buf.size()) {
    auto tag_res = detail::read_pb_varint(buf, pos);
    if (!tag_res) return Error{tag_res.error()};
    pos = tag_res.value().next_pos;
    const uint32_t fnum = static_cast<uint32_t>(tag_res.value().val >> 3);
    const uint32_t wt = static_cast<uint32_t>(tag_res.value().val & 7u);
    if (wt == 2 && (fnum == 1 || fnum == 2 || fnum == 15)) {
      auto s_res = detail::read_pb_bytes(buf, pos);
      if (!s_res) return Error{s_res.error()};
      pos = s_res.value().next_pos;
      const auto sp = s_res.value().slice;
      if (fnum == 1) {
        req.files_to_generate.emplace_back(reinterpret_cast<const char*>(sp.data()), sp.size());
      } else if (fnum == 2) {
        req.parameter.assign(reinterpret_cast<const char*>(sp.data()), sp.size());
      } else {
        auto fd = parse_file_descriptor_proto(sp);
        if (!fd) return Error{fd.error()};
        req.proto_files.push_back(std::move(fd.value()));
      }
    } else {
      auto sk = detail::skip_pb_field(buf, pos, wt);
      if (!sk) return Error{sk.error()};
      pos = sk.value();
    }
  }
  return req;
}

[[nodiscard]] inline std::vector<uint8_t> encode_code_generator_response(
    std::span<const GeneratedFile> files,
    std::string_view error_msg = {}) {
  std::vector<uint8_t> out;
  // Advertise FEATURE_PROTO3_OPTIONAL (1) | FEATURE_SUPPORTS_EDITIONS (2) = 3,
  // covering EDITION_2023 (1000) through EDITION_2026 (1002).
  detail::write_pb_varint(out, (2ULL << 3) | 0u);
  detail::write_pb_varint(out, 3ULL);
  detail::write_pb_varint(out, (3ULL << 3) | 0u);
  detail::write_pb_varint(out, 1000ULL);
  detail::write_pb_varint(out, (4ULL << 3) | 0u);
  detail::write_pb_varint(out, 1002ULL);
  if (!error_msg.empty()) {
    detail::write_pb_string_field(out, 1, error_msg);
    return out;
  }

  for (const auto& f : files) {
    std::vector<uint8_t> file_buf;
    file_buf.reserve(f.name.size() + f.content.size() + 32);
    detail::write_pb_string_field(file_buf, 1, f.name);
    detail::write_pb_string_field(file_buf, 15, f.content);
    detail::write_pb_varint(out, (15ULL << 3) | 2u);
    detail::write_pb_varint(out, file_buf.size());
    out.insert(out.end(), file_buf.begin(), file_buf.end());
  }
  return out;
}

// ============================================================================
// Descriptor-Driven DynamicMessage & OmniBuf Serialization (TIER_PROTOBUF_TYPES)
// ============================================================================

struct MessageDescriptor;

struct FieldDesc {
  uint32_t number = 0;
  std::string name;
  FieldType type = FieldType::Uint32;
  bool is_repeated = false;
  bool is_map = false;
  bool has_explicit_presence = false;
  bool is_closed_enum = false;
  std::optional<uint32_t> real_oneof_index;
  FieldType map_key_type = FieldType::String;
  FieldType map_val_type = FieldType::Uint64;
  const MessageDescriptor* message_desc = nullptr;
  ScalarValue default_value{uint32_t{0}};

  [[nodiscard]] const ScalarValue& default_scalar() const noexcept { return default_value; }
};

struct MessageDescriptor {
  std::string full_name;
  std::string short_name;
  std::vector<FieldDesc> fields;
  std::unordered_map<uint32_t, size_t> field_index_by_number;

  [[nodiscard]] const FieldDesc* find_field(uint32_t number) const noexcept {
    auto it = field_index_by_number.find(number);
    return (it != field_index_by_number.end()) ? &fields[it->second] : nullptr;
  }
};

[[nodiscard]] inline Result<uint8_t> proto_type_to_wire_type(FieldType t) {
  switch (t) {
    case FieldType::Uint32:
    case FieldType::Uint64:
      return WireUint;
    case FieldType::Enum:
    case FieldType::Int32:
    case FieldType::Sint32:
    case FieldType::Int64:
    case FieldType::Sint64:
      return WireSint;
    case FieldType::Bool:
      return WireBoolFalse;
    case FieldType::Fixed32:
      return WireFixed32;
    case FieldType::Sfixed32:
      return WireSfixed32;
    case FieldType::Float:
      return WireFloat32;
    case FieldType::Fixed64:
      return WireFixed64;
    case FieldType::Sfixed64:
      return WireSfixed64;
    case FieldType::Double:
      return WireFloat64;
    case FieldType::String:
      return WireString;
    case FieldType::Bytes:
      return WireBytes;
    case FieldType::Message:
      return WireSubMsg;
    default:
      return Error{"omnibuf::proto: unsupported FieldDescriptorProto.Type"};
  }
}

class DynamicMessage;

struct MapKey {
  std::variant<bool, uint64_t, int64_t, std::string> key;

  bool operator<(const MapKey& other) const noexcept { return key < other.key; }
  bool operator==(const MapKey& other) const noexcept { return key == other.key; }
};

class DynamicMessage {
 public:
  struct FieldValue {
    bool present = false;
    ScalarValue scalar;
    std::unique_ptr<DynamicMessage> submsg;
    std::vector<ScalarValue> scalar_list;
    std::vector<std::unique_ptr<DynamicMessage>> submsg_list;
    std::map<MapKey, ScalarValue> scalar_map;
    std::map<MapKey, std::unique_ptr<DynamicMessage>> submsg_map;
  };

  void clear() { fields_.clear(); }

  std::map<uint32_t, FieldValue>& mutable_fields() noexcept { return fields_; }
  const std::map<uint32_t, FieldValue>& fields() const noexcept { return fields_; }

  [[nodiscard]] bool has_field(uint32_t field_num) const noexcept {
    auto it = fields_.find(field_num);
    return it != fields_.end() && it->second.present;
  }

  [[nodiscard]] const ScalarValue& get_scalar(const FieldDesc& fd) const noexcept {
    auto it = fields_.find(fd.number);
    if (it != fields_.end() && it->second.present) {
      return it->second.scalar;
    }
    return fd.default_value;
  }

  [[nodiscard]] Result<ScalarValue> get_scalar(const MessageDescriptor& md,
                                               uint32_t field_num) const {
    const FieldDesc* fd = md.find_field(field_num);
    if (fd == nullptr) {
      return Error{"omnibuf::proto: unknown field number"};
    }
    return get_scalar(*fd);
  }

  static const ScalarValue& default_scalar(const FieldDesc& fd) noexcept {
    return fd.default_value;
  }

  static ScalarValue default_scalar(FieldType t) {
    switch (t) {
      case FieldType::Bool:
        return false;
      case FieldType::Uint32:
      case FieldType::Fixed32:
        return uint32_t{0};
      case FieldType::Uint64:
      case FieldType::Fixed64:
        return uint64_t{0};
      case FieldType::Int32:
      case FieldType::Sint32:
      case FieldType::Sfixed32:
      case FieldType::Enum:
        return int32_t{0};
      case FieldType::Int64:
      case FieldType::Sint64:
      case FieldType::Sfixed64:
        return int64_t{0};
      case FieldType::Float:
        return 0.0f;
      case FieldType::Double:
        return 0.0;
      case FieldType::String:
        return std::string{};
      case FieldType::Bytes:
        return std::vector<uint8_t>{};
      default:
        return uint32_t{0};
    }
  }

 private:
  std::map<uint32_t, FieldValue> fields_;
};

class DescriptorPool {
 public:
  Result<void> add_file_descriptor_set(const FileDescriptorSet& fds) {
    FileDescriptorSet resolved_fds = fds;
    for (auto& file : resolved_fds.files) {
      auto rr = resolve_edition_file(file);
      if (!rr) return rr;
    }

    struct RawEntry {
      DescriptorProto proto;
      std::string syntax;
      bool is_edition = false;
    };
    std::unordered_map<std::string, RawEntry> raw_map;

    auto register_rec = [&](auto& self,
                            const std::string& prefix,
                            const DescriptorProto& d,
                            const std::string& syntax,
                            bool is_edition) -> void {
      const std::string full = prefix.empty() ? d.name : (prefix + "." + d.name);
      raw_map[full] = RawEntry{d, syntax, is_edition};
      for (const auto& e : d.enum_types) {
        enums_[full + "." + e.name] = e;
      }
      if (!d.map_entry && messages_.find(full) == messages_.end()) {
        auto md = std::make_unique<MessageDescriptor>();
        md->full_name = full;
        md->short_name = d.name;
        messages_[full] = std::move(md);
      }
      for (const auto& nested : d.nested_types) {
        self(self, full, nested, syntax, is_edition);
      }
    };

    for (const auto& file : resolved_fds.files) {
      if (file.has_extensions) {
        return Error{"omnibuf::proto: proto2 extensions are not supported"};
      }
      if (!is_valid_utf8(file.name) || !is_valid_utf8(file.package)) {
        return Error{"omnibuf::proto: invalid UTF-8 in file descriptor"};
      }
      const bool is_edition = (file.edition != 0);
      for (const auto& e : file.enum_types) {
        const std::string e_full = file.package.empty() ? e.name : (file.package + "." + e.name);
        enums_[e_full] = e;
      }
      for (const auto& msg : file.message_types) {
        register_rec(register_rec, file.package, msg, file.syntax, is_edition);
      }
    }

    auto clean_name = [](std::string_view tn) -> std::string {
      if (!tn.empty() && tn.front() == '.') tn.remove_prefix(1);
      return std::string(tn);
    };

    for (auto& [full, md_ptr] : messages_) {
      auto raw_it = raw_map.find(full);
      if (raw_it == raw_map.end() || !md_ptr->fields.empty()) continue;
      const auto& dp = raw_it->second.proto;
      if (dp.has_extensions) {
        return Error{"omnibuf::proto: proto2 extensions are not supported"};
      }
      if (!is_valid_utf8(dp.name)) {
        return Error{"omnibuf::proto: invalid UTF-8 in message name"};
      }
      const bool is_edition = raw_it->second.is_edition;
      const bool is_proto2 =
          !is_edition && (raw_it->second.syntax == "proto2" || raw_it->second.syntax.empty());

      for (const auto& f : dp.fields) {
        if (!is_valid_utf8(f.name)) {
          return Error{"omnibuf::proto: invalid UTF-8 in field name"};
        }
        if (!f.extendee.empty()) {
          return Error{"omnibuf::proto: proto2 extensions are not supported"};
        }
        if (f.number == 0 || f.number > MAX_FIELD_NUMBER) {
          return Error{"omnibuf::proto: field number out of range on " + full + "." + f.name};
        }
        if (md_ptr->field_index_by_number.contains(f.number)) {
          return Error{"omnibuf::proto: duplicate field number on " + full + "." + f.name};
        }
        if (!f.has_type || f.type == FieldType::Unknown) {
          return Error{"omnibuf::proto: missing or unknown field type on " + full + "." + f.name};
        }
        if (f.type == FieldType::Group) {
          return Error{"omnibuf::proto: TYPE_GROUP is not supported"};
        }
        if (f.label == FieldLabel::Unknown) {
          return Error{"omnibuf::proto: unknown field label on " + full + "." + f.name};
        }
        if (f.label == FieldLabel::Required) {
          return Error{"omnibuf::proto: proto2 required fields are not supported"};
        }
        if (is_proto2 && !f.default_value.empty()) {
          return Error{"omnibuf::proto: proto2 custom default values are not supported"};
        }
        FieldDesc fd;
        fd.number = f.number;
        fd.name = f.name;
        fd.type = f.type;
        fd.is_repeated = (f.label == FieldLabel::Repeated);
        const bool has_real_oneof =
            f.oneof_index.has_value() && !f.proto3_optional && *f.oneof_index < dp.oneof_decls.size();
        if (has_real_oneof) {
          fd.real_oneof_index = *f.oneof_index;
        }
        fd.has_explicit_presence =
            has_real_oneof ||
            (!fd.is_repeated &&
             (f.type == FieldType::Message || f.proto3_optional || is_proto2));

        if (f.type == FieldType::Enum) {
          auto eit = enums_.find(clean_name(f.type_name));
          const EnumDescriptorProto* ed = (eit != enums_.end()) ? &eit->second : nullptr;
          fd.is_closed_enum = (ed != nullptr && ed->is_closed);
          if (!fd.is_repeated) {
            if (!f.default_value.empty() && !fd.has_explicit_presence) {
              return Error{
                  "omnibuf::proto: default values are only supported on explicit-presence scalar and enum fields"};
            }
            auto def_r = parse_scalar_default(f, ed);
            if (!def_r) return Error{def_r.error()};
            fd.default_value = std::move(def_r.value());
          } else if (!f.default_value.empty()) {
            return Error{"omnibuf::proto: repeated fields cannot have default values"};
          }
        } else if (f.type != FieldType::Message) {
          if (!fd.is_repeated) {
            if (!f.default_value.empty() && !fd.has_explicit_presence) {
              return Error{
                  "omnibuf::proto: default values are only supported on explicit-presence scalar and enum fields"};
            }
            auto def_r = parse_scalar_default(f, nullptr);
            if (!def_r) return Error{def_r.error()};
            fd.default_value = std::move(def_r.value());
          } else if (!f.default_value.empty()) {
            return Error{"omnibuf::proto: repeated fields cannot have default values"};
          }
        } else if (!f.default_value.empty()) {
          return Error{"omnibuf::proto: message fields cannot have default values"};
        }

        if (f.type == FieldType::Message) {
          const std::string target_name = clean_name(f.type_name);
          auto target_raw = raw_map.find(target_name);
          if (target_raw != raw_map.end() && target_raw->second.proto.map_entry) {
            fd.is_map = true;
            fd.is_repeated = false;
            fd.has_explicit_presence = false;
            bool has_k = false;
            bool has_v = false;
            for (const auto& mf : target_raw->second.proto.fields) {
              if (mf.number == 1 && mf.has_type) {
                fd.map_key_type = mf.type;
                has_k = true;
              }
              if (mf.number == 2 && mf.has_type) {
                fd.map_val_type = mf.type;
                has_v = true;
                if (mf.type == FieldType::Enum) {
                  auto eit = enums_.find(clean_name(mf.type_name));
                  if (eit != enums_.end() && eit->second.is_closed) {
                    fd.is_closed_enum = true;
                  }
                }
                if (mf.type == FieldType::Message) {
                  auto vit = messages_.find(clean_name(mf.type_name));
                  if (vit == messages_.end()) {
                    return Error{"omnibuf::proto: missing map value message descriptor"};
                  }
                  fd.message_desc = vit->second.get();
                }
              }
            }
            if (!has_k || !has_v) {
              return Error{"omnibuf::proto: malformed map_entry descriptor"};
            }
            auto kwt = proto_type_to_wire_type(fd.map_key_type);
            auto vwt = proto_type_to_wire_type(fd.map_val_type);
            if (!kwt || !vwt || !is_valid_map_key_wire_type(kwt.value()) ||
                !is_valid_map_val_wire_type(vwt.value())) {
              return Error{"omnibuf::proto: invalid map key/value type in descriptor"};
            }
          } else {
            auto mit = messages_.find(target_name);
            if (mit == messages_.end()) {
              return Error{"omnibuf::proto: missing sub-message descriptor: " + target_name};
            }
            fd.message_desc = mit->second.get();
          }
        }
        md_ptr->field_index_by_number[fd.number] = md_ptr->fields.size();
        md_ptr->fields.push_back(std::move(fd));
      }
    }
    return Result<void>::success();
  }

  Result<void> add_file_descriptor_set_bytes(std::span<const uint8_t> bytes) {
    auto fds = parse_file_descriptor_set(bytes);
    if (!fds) return Error{fds.error()};
    return add_file_descriptor_set(fds.value());
  }

  Result<void> load_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      return Error{"omnibuf::proto: failed to open descriptor file: " + path};
    }
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
    return add_file_descriptor_set_bytes(bytes);
  }

  [[nodiscard]] const MessageDescriptor* find_message(std::string_view full_name) const noexcept {
    if (!full_name.empty() && full_name.front() == '.') full_name.remove_prefix(1);
    auto it = messages_.find(std::string(full_name));
    return (it != messages_.end()) ? it->second.get() : nullptr;
  }

 private:
  std::unordered_map<std::string, std::unique_ptr<MessageDescriptor>> messages_;
  std::unordered_map<std::string, EnumDescriptorProto> enums_;
};

namespace detail {

inline std::shared_ptr<SchemaMeta> build_proto_schema_meta(const MessageDescriptor* md,
                                                           int schema_depth,
                                                           std::set<std::string_view>& active,
                                                           bool* cyclic = nullptr) {
  if (md == nullptr || schema_depth + 1 > MAX_CONTAINER_DEPTH) {
    return nullptr;
  }
  if (active.contains(md->full_name)) {
    if (cyclic != nullptr) *cyclic = true;
    return nullptr;
  }
  active.insert(md->full_name);
  auto meta = std::make_shared<SchemaMeta>();
  meta->type_name = md->short_name;
  for (const auto& fd : md->fields) {
    meta->fields[fd.number] = fd.name;
    if (fd.message_desc != nullptr && schema_depth + 3 <= MAX_CONTAINER_DEPTH) {
      if (auto child =
              build_proto_schema_meta(fd.message_desc, schema_depth + 2, active, cyclic)) {
        meta->children[fd.number] = std::move(child);
      }
    }
  }
  active.erase(md->full_name);
  return meta;
}

inline std::shared_ptr<SchemaMeta> build_proto_value_schema_meta(const MessageDescriptor* md,
                                                                 const DynamicMessage& msg,
                                                                 int schema_depth) {
  if (md == nullptr || schema_depth + 1 > MAX_CONTAINER_DEPTH) {
    return nullptr;
  }
  auto meta = std::make_shared<SchemaMeta>();
  meta->type_name = md->short_name;
  for (const auto& fd : md->fields) {
    meta->fields[fd.number] = fd.name;
    if (fd.message_desc == nullptr || schema_depth + 3 > MAX_CONTAINER_DEPTH) {
      continue;
    }
    auto it = msg.fields().find(fd.number);
    if (it == msg.fields().end()) continue;
    const auto& fv = it->second;
    std::shared_ptr<SchemaMeta> child;
    if (fd.is_map) {
      for (const auto& [_, sub] : fv.submsg_map) {
        if (sub) {
          child = merge_schema_meta(
              child, build_proto_value_schema_meta(fd.message_desc, *sub, schema_depth + 2));
        }
      }
    } else if (fd.is_repeated) {
      for (const auto& sub : fv.submsg_list) {
        if (sub) {
          child = merge_schema_meta(
              child, build_proto_value_schema_meta(fd.message_desc, *sub, schema_depth + 2));
        }
      }
    } else if (fv.submsg) {
      child = build_proto_value_schema_meta(fd.message_desc, *fv.submsg, schema_depth + 2);
    }
    if (child) {
      meta->children[fd.number] = std::move(child);
    }
  }
  return meta;
}

[[nodiscard]] inline Result<void> append_proto_scalar(std::vector<uint8_t>& dst,
                                                      FieldType t,
                                                      const ScalarValue& val) {
  switch (t) {
    case FieldType::Bool:
      dst.push_back(std::get<bool>(val) ? uint8_t{1} : uint8_t{0});
      return Result<void>::success();
    case FieldType::Uint32:
      append_varint(dst, std::get<uint32_t>(val));
      return Result<void>::success();
    case FieldType::Uint64:
      append_varint(dst, std::get<uint64_t>(val));
      return Result<void>::success();
    case FieldType::Int32:
    case FieldType::Sint32:
    case FieldType::Enum:
      append_varint(dst, encode_zigzag(std::get<int32_t>(val)));
      return Result<void>::success();
    case FieldType::Int64:
    case FieldType::Sint64:
      append_varint(dst, encode_zigzag(std::get<int64_t>(val)));
      return Result<void>::success();
    case FieldType::Fixed32:
      append_u32_le(dst, std::get<uint32_t>(val));
      return Result<void>::success();
    case FieldType::Sfixed32:
      append_u32_le(dst, static_cast<uint32_t>(std::get<int32_t>(val)));
      return Result<void>::success();
    case FieldType::Float:
      append_u32_le(dst, float32_to_bits(std::get<float>(val)));
      return Result<void>::success();
    case FieldType::Fixed64:
      append_u64_le(dst, std::get<uint64_t>(val));
      return Result<void>::success();
    case FieldType::Sfixed64:
      append_u64_le(dst, static_cast<uint64_t>(std::get<int64_t>(val)));
      return Result<void>::success();
    case FieldType::Double:
      append_u64_le(dst, float64_to_bits(std::get<double>(val)));
      return Result<void>::success();
    case FieldType::String: {
      const auto& s = std::get<std::string>(val);
      if (!is_valid_utf8(s)) {
        return Error{"omnibuf::proto: string contains invalid UTF-8"};
      }
      append_varint(dst, s.size());
      dst.insert(dst.end(), s.begin(), s.end());
      return Result<void>::success();
    }
    case FieldType::Bytes: {
      const auto& b = std::get<std::vector<uint8_t>>(val);
      append_varint(dst, b.size());
      dst.insert(dst.end(), b.begin(), b.end());
      return Result<void>::success();
    }
    default:
      return Error{"omnibuf::proto: unsupported scalar type"};
  }
}

[[nodiscard]] inline Result<void> append_proto_map_key(std::vector<uint8_t>& dst,
                                                       FieldType kt,
                                                       const MapKey& k) {
  switch (kt) {
    case FieldType::Bool:
      dst.push_back(std::get<bool>(k.key) ? uint8_t{1} : uint8_t{0});
      return Result<void>::success();
    case FieldType::Uint32:
    case FieldType::Uint64:
      append_varint(dst, std::get<uint64_t>(k.key));
      return Result<void>::success();
    case FieldType::Int32:
    case FieldType::Sint32:
    case FieldType::Int64:
    case FieldType::Sint64:
      append_varint(dst, encode_zigzag(std::get<int64_t>(k.key)));
      return Result<void>::success();
    case FieldType::Fixed32:
      append_u32_le(dst, static_cast<uint32_t>(std::get<uint64_t>(k.key)));
      return Result<void>::success();
    case FieldType::Sfixed32:
      append_u32_le(dst, static_cast<uint32_t>(static_cast<int32_t>(std::get<int64_t>(k.key))));
      return Result<void>::success();
    case FieldType::Fixed64:
      append_u64_le(dst, std::get<uint64_t>(k.key));
      return Result<void>::success();
    case FieldType::Sfixed64:
      append_u64_le(dst, static_cast<uint64_t>(std::get<int64_t>(k.key)));
      return Result<void>::success();
    case FieldType::String: {
      const auto& s = std::get<std::string>(k.key);
      if (!is_valid_utf8(s)) return Error{"omnibuf::proto: map key invalid UTF-8"};
      append_varint(dst, s.size());
      dst.insert(dst.end(), s.begin(), s.end());
      return Result<void>::success();
    }
    default:
      return Error{"omnibuf::proto: unsupported map key type"};
  }
}

struct DecodedScalar {
  ScalarValue val;
  size_t next_pos = 0;
};

[[nodiscard]] inline Result<DecodedScalar> decode_proto_scalar(std::span<const uint8_t> data,
                                                               size_t pos,
                                                               FieldType t) {
  switch (t) {
    case FieldType::Bool: {
      if (pos >= data.size() || data[pos] > 1u) return Error{"omnibuf::proto: invalid bool"};
      return DecodedScalar{data[pos] == 1u, pos + 1};
    }
    case FieldType::Uint32: {
      const auto [v, vn] = decode_varint(data.subspan(pos));
      if (vn == 0) return Error{"omnibuf::proto: truncated uint32"};
      return DecodedScalar{static_cast<uint32_t>(v), pos + vn};
    }
    case FieldType::Uint64: {
      const auto [v, vn] = decode_varint(data.subspan(pos));
      if (vn == 0) return Error{"omnibuf::proto: truncated uint64"};
      return DecodedScalar{v, pos + vn};
    }
    case FieldType::Int32:
    case FieldType::Sint32:
    case FieldType::Enum: {
      const auto [v, vn] = decode_varint(data.subspan(pos));
      if (vn == 0) return Error{"omnibuf::proto: truncated sint32"};
      return DecodedScalar{static_cast<int32_t>(decode_zigzag(v)), pos + vn};
    }
    case FieldType::Int64:
    case FieldType::Sint64: {
      const auto [v, vn] = decode_varint(data.subspan(pos));
      if (vn == 0) return Error{"omnibuf::proto: truncated sint64"};
      return DecodedScalar{decode_zigzag(v), pos + vn};
    }
    case FieldType::Fixed32:
      if (data.size() - pos < 4) return Error{"omnibuf::proto: truncated fixed32"};
      return DecodedScalar{read_u32_le(data.data() + pos), pos + 4};
    case FieldType::Sfixed32:
      if (data.size() - pos < 4) return Error{"omnibuf::proto: truncated sfixed32"};
      return DecodedScalar{static_cast<int32_t>(read_u32_le(data.data() + pos)), pos + 4};
    case FieldType::Float:
      if (data.size() - pos < 4) return Error{"omnibuf::proto: truncated float32"};
      return DecodedScalar{bits_to_float32(read_u32_le(data.data() + pos)), pos + 4};
    case FieldType::Fixed64:
      if (data.size() - pos < 8) return Error{"omnibuf::proto: truncated fixed64"};
      return DecodedScalar{read_u64_le(data.data() + pos), pos + 8};
    case FieldType::Sfixed64:
      if (data.size() - pos < 8) return Error{"omnibuf::proto: truncated sfixed64"};
      return DecodedScalar{static_cast<int64_t>(read_u64_le(data.data() + pos)), pos + 8};
    case FieldType::Double:
      if (data.size() - pos < 8) return Error{"omnibuf::proto: truncated float64"};
      return DecodedScalar{bits_to_float64(read_u64_le(data.data() + pos)), pos + 8};
    case FieldType::String: {
      auto s_res = read_str_slice(data, pos);
      if (!s_res) return Error{s_res.error()};
      const auto sp = s_res.value().slice;
      return DecodedScalar{std::string(reinterpret_cast<const char*>(sp.data()), sp.size()),
                           s_res.value().next_pos};
    }
    case FieldType::Bytes: {
      auto b_res = read_len_slice(data, pos, 0);
      if (!b_res) return Error{b_res.error()};
      const auto sp = b_res.value().slice;
      return DecodedScalar{std::vector<uint8_t>(sp.begin(), sp.end()), b_res.value().next_pos};
    }
    default:
      return Error{"omnibuf::proto: unsupported scalar type"};
  }
}

struct DecodedMapKey {
  MapKey key;
  size_t next_pos = 0;
};

[[nodiscard]] inline Result<DecodedMapKey> decode_proto_map_key(std::span<const uint8_t> data,
                                                                size_t pos,
                                                                FieldType kt) {
  auto sc = decode_proto_scalar(data, pos, kt);
  if (!sc) return Error{sc.error()};
  MapKey mk;
  switch (kt) {
    case FieldType::Bool:
      mk.key = std::get<bool>(sc.value().val);
      break;
    case FieldType::Uint32:
    case FieldType::Fixed32:
      mk.key = static_cast<uint64_t>(std::get<uint32_t>(sc.value().val));
      break;
    case FieldType::Uint64:
    case FieldType::Fixed64:
      mk.key = std::get<uint64_t>(sc.value().val);
      break;
    case FieldType::Int32:
    case FieldType::Sint32:
    case FieldType::Sfixed32:
      mk.key = static_cast<int64_t>(std::get<int32_t>(sc.value().val));
      break;
    case FieldType::Int64:
    case FieldType::Sint64:
    case FieldType::Sfixed64:
      mk.key = std::get<int64_t>(sc.value().val);
      break;
    case FieldType::String:
      mk.key = std::move(std::get<std::string>(sc.value().val));
      break;
    default:
      return Error{"omnibuf::proto: invalid map key type"};
  }
  return DecodedMapKey{std::move(mk), sc.value().next_pos};
}

[[nodiscard]] inline Result<void> encode_dynamic_msg(std::vector<uint8_t>& dst,
                                                     const MessageDescriptor& md,
                                                     const DynamicMessage& msg,
                                                     int depth = 0) {
  if (depth > MAX_CONTAINER_DEPTH) {
    return Error{"omnibuf::proto: nesting depth exceeds MAX_CONTAINER_DEPTH"};
  }
  const auto& fv_map = msg.fields();
  for (const auto& fd : md.fields) {
    auto it = fv_map.find(fd.number);
    const bool has = (it != fv_map.end() && it->second.present);
    if (fd.has_explicit_presence && !has) {
      continue;
    }

    if (fd.is_map) {
      if (depth + 1 > MAX_CONTAINER_DEPTH) {
        return Error{"omnibuf::proto: map nesting depth exceeds MAX_CONTAINER_DEPTH"};
      }
      auto key_wt = proto_type_to_wire_type(fd.map_key_type);
      auto val_wt = proto_type_to_wire_type(fd.map_val_type);
      if (!key_wt || !val_wt) return Error{"omnibuf::proto: invalid map wire type"};
      append_tag(dst, fd.number, WireMap);
      const size_t len_pos = dst.size();
      dst.push_back(0);
      dst.push_back(0);
      dst.push_back(key_wt.value());
      dst.push_back(val_wt.value());
      if (!has) {
        append_varint(dst, 0);
      } else if (fd.map_val_type == FieldType::Message) {
        const auto& mp = it->second.submsg_map;
        append_varint(dst, mp.size());
        for (const auto& [k, v_ptr] : mp) {
          auto kr = append_proto_map_key(dst, fd.map_key_type, k);
          if (!kr) return kr;
          const size_t v_pos = dst.size();
          dst.push_back(0);
          dst.push_back(0);
          if (v_ptr) {
            auto vr = encode_dynamic_msg(dst, *fd.message_desc, *v_ptr, depth + 2);
            if (!vr) return vr;
          } else if (depth + 2 > MAX_CONTAINER_DEPTH) {
            return Error{"omnibuf::proto: nesting depth exceeds MAX_CONTAINER_DEPTH"};
          }
          backpatch_container_len(dst, v_pos);
        }
      } else {
        const auto& mp = it->second.scalar_map;
        append_varint(dst, mp.size());
        for (const auto& [k, v] : mp) {
          auto kr = append_proto_map_key(dst, fd.map_key_type, k);
          if (!kr) return kr;
          auto vr = append_proto_scalar(dst, fd.map_val_type, v);
          if (!vr) return vr;
        }
      }
      backpatch_container_len(dst, len_pos);
      continue;
    }

    if (fd.is_repeated) {
      if (depth + 1 > MAX_CONTAINER_DEPTH) {
        return Error{"omnibuf::proto: array nesting depth exceeds MAX_CONTAINER_DEPTH"};
      }
      auto elem_wt = proto_type_to_wire_type(fd.type);
      if (!elem_wt) return Error{elem_wt.error()};
      append_tag(dst, fd.number, WireArray);
      const size_t len_pos = dst.size();
      dst.push_back(0);
      dst.push_back(0);
      dst.push_back(elem_wt.value());
      if (!has) {
        append_varint(dst, 0);
      } else if (fd.type == FieldType::Message) {
        const auto& list = it->second.submsg_list;
        append_varint(dst, list.size());
        for (const auto& elem_ptr : list) {
          const size_t e_pos = dst.size();
          dst.push_back(0);
          dst.push_back(0);
          if (elem_ptr) {
            auto er = encode_dynamic_msg(dst, *fd.message_desc, *elem_ptr, depth + 2);
            if (!er) return er;
          } else if (depth + 2 > MAX_CONTAINER_DEPTH) {
            return Error{"omnibuf::proto: nesting depth exceeds MAX_CONTAINER_DEPTH"};
          }
          backpatch_container_len(dst, e_pos);
        }
      } else {
        const auto& list = it->second.scalar_list;
        append_varint(dst, list.size());
        for (const auto& elem : list) {
          auto er = append_proto_scalar(dst, fd.type, elem);
          if (!er) return er;
        }
      }
      backpatch_container_len(dst, len_pos);
      continue;
    }

    if (fd.type == FieldType::Message) {
      if (!has || !it->second.submsg) continue;
      append_tag(dst, fd.number, WireSubMsg);
      const size_t len_pos = dst.size();
      dst.push_back(0);
      dst.push_back(0);
      auto sr = encode_dynamic_msg(dst, *fd.message_desc, *it->second.submsg, depth + 1);
      if (!sr) return sr;
      backpatch_container_len(dst, len_pos);
      continue;
    }

    const ScalarValue& val = has ? it->second.scalar : fd.default_value;
    if (fd.type == FieldType::Bool) {
      append_tag(dst, fd.number, std::get<bool>(val) ? WireBoolTrue : WireBoolFalse);
    } else {
      auto wt = proto_type_to_wire_type(fd.type);
      if (!wt) return Error{wt.error()};
      append_tag(dst, fd.number, wt.value());
      auto sr = append_proto_scalar(dst, fd.type, val);
      if (!sr) return sr;
    }
  }
  return Result<void>::success();
}

[[nodiscard]] inline Result<void> decode_dynamic_msg(const MessageDescriptor& md,
                                                     std::span<const uint8_t> data,
                                                     DynamicMessage& out,
                                                     int depth,
                                                     bool merge,
                                                     DecodeState& state) {
  if (depth > state.opts.max_depth) {
    return Error{"omnibuf::proto: nesting depth exceeds max_depth"};
  }
  if (data.size() > state.opts.max_message_bytes) {
    return Error{"omnibuf::proto: message exceeds max_message_bytes"};
  }
  if (!merge) {
    out.clear();
  }
  std::set<uint32_t> seen;
  size_t pos = 0;
  const size_t n = data.size();

  while (pos < n) {
    const auto [tag, tn] = decode_varint(data.subspan(pos));
    if (tn == 0 || (tag >> 4) > MAX_FIELD_NUMBER) {
      return Error{"omnibuf::proto: invalid or truncated tag"};
    }
    pos += tn;
    const uint32_t fnum = static_cast<uint32_t>(tag >> 4);
    const uint8_t wt = static_cast<uint8_t>(tag & 0x0Fu);

    if (fnum == 0) {
      auto f0 = validate_field0(data, pos, wt, depth, state);
      if (!f0) return Error{f0.error()};
      pos = f0.value();
      continue;
    }

    auto idx_it = md.field_index_by_number.find(fnum);
    if (idx_it == md.field_index_by_number.end()) {
      auto sk = validate_value(data, pos, wt, depth, state);
      if (!sk) return Error{sk.error()};
      pos = sk.value();
      continue;
    }

    const auto& fd = md.fields[idx_it->second];
    const bool already_seen = merge || seen.contains(fnum);
    auto erase_oneof_siblings = [&]() {
      if (fd.real_oneof_index.has_value()) {
        for (const auto& sibling : md.fields) {
          if (sibling.real_oneof_index == fd.real_oneof_index && sibling.number != fd.number) {
            out.mutable_fields().erase(sibling.number);
          }
        }
      }
    };

    if (fd.is_map) {
      if (wt != WireMap) {
        auto sk = validate_value(data, pos, wt, depth, state);
        if (!sk) return Error{sk.error()};
        pos = sk.value();
        continue;
      }
      if (depth + 1 > state.opts.max_depth) {
        return Error{"omnibuf::proto: map nesting depth exceeds max_depth"};
      }
      auto body_res = read_len_slice(data, pos, 3);
      if (!body_res) return Error{body_res.error()};
      const auto body = body_res.value().slice;
      const auto hdr = parse_map_header(body);
      if (!hdr.ok) return Error{"omnibuf::proto: invalid WireMap header"};
      auto exp_k = proto_type_to_wire_type(fd.map_key_type);
      auto exp_v = proto_type_to_wire_type(fd.map_val_type);
      if (!exp_k || !exp_v || hdr.key_wt != exp_k.value() || hdr.val_wt != exp_v.value()) {
        return Error{"omnibuf::proto: WireMap wire type mismatch"};
      }
      if (!state.charge_elements(hdr.count)) {
        return Error{"omnibuf::proto: WireMap exceeds max_total_elements"};
      }
      erase_oneof_siblings();
      auto& fv = out.mutable_fields()[fnum];
      fv.present = true;
      if (!already_seen) {
        fv.scalar_map.clear();
        fv.submsg_map.clear();
      }
      seen.insert(fnum);
      size_t p = hdr.pos;
      for (size_t i = 0; i < hdr.count; ++i) {
        auto kr = decode_proto_map_key(body, p, fd.map_key_type);
        if (!kr) return Error{kr.error()};
        p = kr.value().next_pos;
        if (fd.map_val_type == FieldType::Message) {
          auto vs = read_len_slice(body, p, 0);
          if (!vs) return Error{vs.error()};
          auto sub = std::make_unique<DynamicMessage>();
          auto dr =
              decode_dynamic_msg(*fd.message_desc, vs.value().slice, *sub, depth + 2, false, state);
          if (!dr) return Error{dr.error()};
          fv.submsg_map[std::move(kr.value().key)] = std::move(sub);
          p = vs.value().next_pos;
        } else {
          auto vr = decode_proto_scalar(body, p, fd.map_val_type);
          if (!vr) return Error{vr.error()};
          fv.scalar_map[std::move(kr.value().key)] = std::move(vr.value().val);
          p = vr.value().next_pos;
        }
      }
      if (p != body.size()) return Error{"omnibuf::proto: WireMap trailing bytes"};
      pos = body_res.value().next_pos;
      continue;
    }

    if (fd.is_repeated) {
      if (wt != WireArray) {
        auto sk = validate_value(data, pos, wt, depth, state);
        if (!sk) return Error{sk.error()};
        pos = sk.value();
        continue;
      }
      if (depth + 1 > state.opts.max_depth) {
        return Error{"omnibuf::proto: array nesting depth exceeds max_depth"};
      }
      auto body_res = read_len_slice(data, pos, 2);
      if (!body_res) return Error{body_res.error()};
      const auto body = body_res.value().slice;
      const auto hdr = parse_array_header(body);
      if (!hdr.ok) return Error{"omnibuf::proto: invalid WireArray header"};
      auto exp_elem = proto_type_to_wire_type(fd.type);
      if (!exp_elem || hdr.elem_wt != exp_elem.value()) {
        return Error{"omnibuf::proto: WireArray element type mismatch"};
      }
      if (!state.charge_elements(hdr.count)) {
        return Error{"omnibuf::proto: WireArray exceeds max_total_elements"};
      }
      erase_oneof_siblings();
      auto& fv = out.mutable_fields()[fnum];
      fv.present = true;
      if (!already_seen) {
        fv.scalar_list.clear();
        fv.submsg_list.clear();
      }
      seen.insert(fnum);
      size_t p = hdr.pos;
      if (fd.type == FieldType::Message) {
        fv.submsg_list.reserve(
            bounded_reserve_target(fv.submsg_list.capacity(), fv.submsg_list.size(), hdr.count));
        for (size_t i = 0; i < hdr.count; ++i) {
          auto es = read_len_slice(body, p, 0);
          if (!es) return Error{es.error()};
          auto sub = std::make_unique<DynamicMessage>();
          auto dr =
              decode_dynamic_msg(*fd.message_desc, es.value().slice, *sub, depth + 2, false, state);
          if (!dr) return Error{dr.error()};
          fv.submsg_list.push_back(std::move(sub));
          p = es.value().next_pos;
        }
      } else {
        fv.scalar_list.reserve(
            bounded_reserve_target(fv.scalar_list.capacity(), fv.scalar_list.size(), hdr.count));
        for (size_t i = 0; i < hdr.count; ++i) {
          auto er = decode_proto_scalar(body, p, fd.type);
          if (!er) return Error{er.error()};
          fv.scalar_list.push_back(std::move(er.value().val));
          p = er.value().next_pos;
        }
      }
      if (p != body.size()) return Error{"omnibuf::proto: WireArray trailing bytes"};
      pos = body_res.value().next_pos;
      continue;
    }

    if (fd.type == FieldType::Message) {
      if (wt != WireSubMsg) {
        auto sk = validate_value(data, pos, wt, depth, state);
        if (!sk) return Error{sk.error()};
        pos = sk.value();
        continue;
      }
      auto sub_res = read_len_slice(data, pos, 0);
      if (!sub_res) return Error{sub_res.error()};
      erase_oneof_siblings();
      auto& fv = out.mutable_fields()[fnum];
      fv.present = true;
      if (!fv.submsg || !already_seen) {
        fv.submsg = std::make_unique<DynamicMessage>();
      }
      seen.insert(fnum);
      auto dr = decode_dynamic_msg(
          *fd.message_desc, sub_res.value().slice, *fv.submsg, depth + 1, already_seen, state);
      if (!dr) return Error{dr.error()};
      pos = sub_res.value().next_pos;
      continue;
    }

    if (fd.type == FieldType::Bool) {
      if (wt != WireBoolFalse && wt != WireBoolTrue) {
        auto sk = validate_value(data, pos, wt, depth, state);
        if (!sk) return Error{sk.error()};
        pos = sk.value();
        continue;
      }
      erase_oneof_siblings();
      auto& fv = out.mutable_fields()[fnum];
      fv.present = true;
      fv.scalar = (wt == WireBoolTrue);
      seen.insert(fnum);
      continue;
    }

    auto exp_wt = proto_type_to_wire_type(fd.type);
    if (!exp_wt || wt != exp_wt.value()) {
      auto sk = validate_value(data, pos, wt, depth, state);
      if (!sk) return Error{sk.error()};
      pos = sk.value();
      continue;
    }
    auto sr = decode_proto_scalar(data, pos, fd.type);
    if (!sr) return Error{sr.error()};
    erase_oneof_siblings();
    auto& fv = out.mutable_fields()[fnum];
    fv.present = true;
    fv.scalar = std::move(sr.value().val);
    seen.insert(fnum);
    pos = sr.value().next_pos;
  }

  return Result<void>::success();
}

}  // namespace detail

[[nodiscard]] inline Result<void> from_binary(const MessageDescriptor& desc,
                                              std::span<const uint8_t> data,
                                              DynamicMessage& out,
                                              DecodeOptions opts = {}) {
  DecodeState state{opts, 0};
  return detail::decode_dynamic_msg(desc, data, out, 0, false, state);
}

[[nodiscard]] inline Result<std::vector<uint8_t>> to_binary(const MessageDescriptor& desc,
                                                            const DynamicMessage& msg,
                                                            MarshalOptions opts = {}) {
  std::vector<uint8_t> dst;
  dst.reserve(256);
  if (opts.self_describing) {
    std::set<std::string_view> active;
    bool cyclic = false;
    auto meta = detail::build_proto_schema_meta(&desc, 1, active, &cyclic);
    if (cyclic) {
      meta = detail::build_proto_value_schema_meta(&desc, msg, 1);
    }
    if (meta) {
      auto f0_res = try_append_field0_schema_meta(dst, *meta);
      if (!f0_res) return Error{f0_res.error()};
    }
  }
  auto res = detail::encode_dynamic_msg(dst, desc, msg);
  if (!res) return Error{res.error()};
  return dst;
}

}  // namespace omnibuf::proto
