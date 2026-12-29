#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "omnibuf/descriptor.hpp"
#include "omnibuf/varint.hpp"

namespace {

using omnibuf::proto::CodeGeneratorRequest;
using omnibuf::proto::DescriptorProto;
using omnibuf::proto::EnumDescriptorProto;
using omnibuf::proto::FieldDescriptorProto;
using omnibuf::proto::FieldLabel;
using omnibuf::proto::FieldType;
using omnibuf::proto::FileDescriptorProto;
using omnibuf::proto::GeneratedFile;

struct MapEntryInfo {
  FieldType key_type = FieldType::String;
  FieldType val_type = FieldType::Uint64;
  std::string val_type_name;
};

struct MessageRecord {
  std::string full_proto_name;
  std::string source_file;
  std::string cpp_qualified;     // e.g. ::omnibuf::test::EdgeShowcase::InnerPayload
  std::string cpp_local_path;    // relative to file namespace, e.g. EdgeShowcase::InnerPayload
  std::string struct_ident;      // e.g. InnerPayload
  std::string opaque_qualified;   // e.g. ::omnibuf::test::OpaqueEdgeShowcase_InnerPayload
  std::string opaque_ident;       // e.g. OpaqueEdgeShowcase_InnerPayload
  std::string view_qualified;     // e.g. ::omnibuf::test::EdgeShowcase_InnerPayloadView
  std::string view_ident;         // e.g. EdgeShowcase_InnerPayloadView
  std::string borrowed_qualified; // e.g. ::omnibuf::test::EdgeShowcase_InnerPayloadBorrowed
  std::string borrowed_ident;     // e.g. EdgeShowcase_InnerPayloadBorrowed
  const DescriptorProto* desc = nullptr;
  bool is_proto2 = false;
};

struct EnumRecord {
  std::string cpp_name;
  const EnumDescriptorProto* desc = nullptr;
  bool is_closed = false;
};

struct TypeCatalog {
  std::unordered_map<std::string, MapEntryInfo> map_entries;
  std::unordered_map<std::string, std::string> enum_cpp_names;
  std::unordered_map<std::string, EnumRecord> enums;
  std::unordered_map<std::string, MessageRecord> messages;
};

std::string trim_leading_dot(std::string_view s) {
  if (!s.empty() && s.front() == '.') {
    s.remove_prefix(1);
  }
  return std::string(s);
}

bool is_cpp_keyword(std::string_view name) {
  static const std::unordered_set<std::string_view> kKeywords = {
      "alignas",       "alignof",      "and",          "and_eq",     "asm",
      "auto",          "bitand",       "bitor",        "bool",       "break",
      "case",          "catch",        "char",         "char8_t",    "char16_t",
      "char32_t",      "class",        "compl",        "concept",    "const",
      "consteval",     "constexpr",    "constinit",    "const_cast", "continue",
      "co_await",      "co_return",    "co_yield",     "decltype",   "default",
      "delete",        "do",           "double",       "dynamic_cast", "else",
      "enum",          "explicit",     "export",       "extern",     "false",
      "float",         "for",          "friend",       "goto",       "if",
      "inline",        "int",          "long",         "mutable",    "namespace",
      "new",           "noexcept",     "not",          "not_eq",     "nullptr",
      "operator",      "or",           "or_eq",        "private",    "protected",
      "public",        "register",     "reinterpret_cast", "requires", "return",
      "short",         "signed",       "sizeof",       "static",     "static_assert",
      "static_cast",   "struct",       "switch",       "template",   "this",
      "thread_local",  "throw",        "true",         "try",        "typedef",
      "typeid",        "typename",     "union",        "unsigned",   "using",
      "virtual",       "void",         "volatile",     "wchar_t",    "while",
      "xor",           "xor_eq",       "NULL",         "stdin",      "stdout",
      "stderr",        "errno"};
  return kKeywords.contains(name);
}

std::string safe_join_ident(std::string_view a, std::string_view b) {
  std::string out(a);
  if (!out.empty() && !b.empty() && out.back() == '_' && b.front() == '_') {
    out.pop_back();
  }
  out.append(b);
  return out;
}

std::string sanitize_basic_ident(std::string_view raw) {
  if (raw.empty()) return "f";
  std::string out;
  out.reserve(raw.size() + 4);
  for (char c : raw) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (std::isalnum(uc)) {
      out.push_back(c);
    } else {
      if (out.empty() || out.back() != '_') {
        out.push_back('_');
      }
    }
  }
  if (out.empty()) out = "f";
  if (std::isdigit(static_cast<unsigned char>(out.front())) || out.front() == '_') {
    out = safe_join_ident("f_", out);
  }
  if (is_cpp_keyword(out)) {
    out = safe_join_ident(out, "_");
  }
  return out;
}

std::string deduplicate_ident(std::string base, const std::unordered_set<std::string>& used) {
  if (!used.contains(base)) return base;
  std::string cand = safe_join_ident(base, "_");
  if (!used.contains(cand)) return cand;
  for (size_t n = 1;; ++n) {
    cand = safe_join_ident(base, "_" + std::to_string(n));
    if (!used.contains(cand)) return cand;
  }
}

std::string sanitize_field_ident(std::string_view raw,
                                 const std::unordered_set<std::string>& local_type_names) {
  static const std::unordered_set<std::string_view> kReservedStructMethods = {
      "clear",
      "schema_meta",
      "value_schema_meta",
      "min_wire_size",
      "try_marshal_omnibuf_fast",
      "marshal_omnibuf_fast",
      "marshal_omnibuf_append",
      "try_marshal_omnibuf",
      "marshal_omnibuf",
      "unmarshal_omnibuf",
      "decode_omnibuf",
      "decode_omnibuf_raw",
  };
  std::string out = sanitize_basic_ident(raw);
  if (kReservedStructMethods.contains(out) || local_type_names.contains(out)) {
    std::string cand = safe_join_ident(out, "_");
    if (!kReservedStructMethods.contains(cand) && !local_type_names.contains(cand)) {
      return cand;
    }
    for (size_t n = 1;; ++n) {
      cand = safe_join_ident(out, "_" + std::to_string(n));
      if (!kReservedStructMethods.contains(cand) && !local_type_names.contains(cand)) {
        return cand;
      }
    }
  }
  return out;
}

std::string to_pascal_case(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 2);
  bool cap_next = true;
  for (char c : s) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (!std::isalnum(uc)) {
      cap_next = true;
      continue;
    }
    if (cap_next) {
      out.push_back(static_cast<char>(std::toupper(uc)));
      cap_next = false;
    } else {
      out.push_back(c);
    }
  }
  if (out.empty()) out = "Value";
  if (std::isdigit(static_cast<unsigned char>(out.front()))) {
    out.insert(out.begin(), 'F');
  }
  return out;
}

std::string proto_package_to_cpp_ns(std::string_view pkg) {
  if (pkg.empty()) return "";
  std::string out;
  size_t start = 0;
  while (start <= pkg.size()) {
    const size_t dot = pkg.find('.', start);
    const std::string_view seg =
        (dot == std::string_view::npos) ? pkg.substr(start) : pkg.substr(start, dot - start);
    if (!seg.empty()) {
      if (!out.empty()) out += "::";
      out += sanitize_basic_ident(seg);
    }
    if (dot == std::string_view::npos) break;
    start = dot + 1;
  }
  return out;
}

std::string header_output_path(std::string_view proto_path) {
  if (proto_path.size() >= 6 && proto_path.substr(proto_path.size() - 6) == ".proto") {
    proto_path.remove_suffix(6);
  }
  return std::string(proto_path) + ".omnibuf.pb.hpp";
}

bool is_valid_map_key_type(FieldType t) {
  switch (t) {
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
    case FieldType::Bool:
    case FieldType::String:
      return true;
    default:
      return false;
  }
}

bool is_supported_field_type(FieldType t) {
  switch (t) {
    case FieldType::Double:
    case FieldType::Float:
    case FieldType::Int64:
    case FieldType::Uint64:
    case FieldType::Int32:
    case FieldType::Fixed64:
    case FieldType::Fixed32:
    case FieldType::Bool:
    case FieldType::String:
    case FieldType::Message:
    case FieldType::Bytes:
    case FieldType::Uint32:
    case FieldType::Enum:
    case FieldType::Sfixed32:
    case FieldType::Sfixed64:
    case FieldType::Sint32:
    case FieldType::Sint64:
      return true;
    default:
      return false;
  }
}

std::optional<std::string> validate_message_tree(const std::string& prefix,
                                                 const DescriptorProto& d,
                                                 bool is_proto2,
                                                 bool is_edition,
                                                 const TypeCatalog& catalog) {
  const std::string full = prefix.empty() ? d.name : (prefix + "." + d.name);
  if (d.has_extensions) {
    if (is_edition) {
      return "omnibuf: editions non-option extensions are not supported in message " + full;
    }
    return "omnibuf: proto2 extensions are not supported in message " + full;
  }
  if (d.map_entry) {
    const FieldDescriptorProto* key_f = nullptr;
    const FieldDescriptorProto* val_f = nullptr;
    for (const auto& f : d.fields) {
      if (f.number == 1) key_f = &f;
      if (f.number == 2) val_f = &f;
    }
    if (!key_f || !val_f || !key_f->has_type || !val_f->has_type) {
      return "omnibuf: malformed map_entry descriptor " + full;
    }
    if (!is_valid_map_key_type(key_f->type)) {
      return "omnibuf: invalid map key type in " + full;
    }
    if (val_f->type == FieldType::Group) {
      return "omnibuf: proto2 groups (TYPE_GROUP) are not supported in " + full;
    }
    if (!is_supported_field_type(val_f->type)) {
      return "omnibuf: unsupported map value type in " + full;
    }
    return std::nullopt;
  }

  for (const auto& f : d.fields) {
    const std::string ffull = full + "." + f.name;
    if (!f.extendee.empty()) {
      return "omnibuf: field extensions are not supported: " + ffull;
    }
    if (f.number == 0 || f.number > omnibuf::MAX_FIELD_NUMBER) {
      return "omnibuf: field number out of OmniBuf range [1..536870911]: " + ffull;
    }
    if (!f.has_type || f.type == FieldType::Unknown) {
      return "omnibuf: unknown or missing descriptor field type: " + ffull;
    }
    if (f.type == FieldType::Group) {
      return "omnibuf: proto2 groups (TYPE_GROUP) are not supported: " + ffull;
    }
    if (!is_supported_field_type(f.type)) {
      return "omnibuf: unsupported descriptor field type: " + ffull;
    }
    if (f.label == FieldLabel::Unknown) {
      return "omnibuf: unknown descriptor field label: " + ffull;
    }
    if (f.label == FieldLabel::Required) {
      return "omnibuf: proto2 required fields (LABEL_REQUIRED) are not supported: " + ffull;
    }
    if (is_proto2 && !f.default_value.empty()) {
      return "omnibuf: proto2 custom default values are not supported: " + ffull;
    }
    if (is_edition) {
      if (!f.default_value.empty()) {
        const bool is_real_oneof = !f.proto3_optional && f.oneof_index.has_value();
        const bool has_explicit_presence =
            is_real_oneof || (f.label != FieldLabel::Repeated && f.type != FieldType::Message &&
                              f.proto3_optional);
        if (!has_explicit_presence || f.label == FieldLabel::Repeated ||
            f.type == FieldType::Message) {
          return "omnibuf: editions default values are only supported on explicit-presence scalar and enum fields: " +
                 ffull;
        }
      }
      if (f.label != FieldLabel::Repeated && f.type != FieldType::Message) {
        const EnumDescriptorProto* ed = nullptr;
        if (f.type == FieldType::Enum) {
          auto eit = catalog.enums.find(trim_leading_dot(f.type_name));
          if (eit != catalog.enums.end()) {
            ed = eit->second.desc;
          }
        }
        auto def_r = omnibuf::proto::parse_scalar_default(f, ed);
        if (!def_r) {
          return def_r.error() + ": " + ffull;
        }
      }
    }
  }
  for (const auto& nested : d.nested_types) {
    if (auto err = validate_message_tree(full, nested, is_proto2, is_edition, catalog)) {
      return err;
    }
  }
  return std::nullopt;
}

std::optional<std::string> validate_target_file(const FileDescriptorProto& file,
                                                const TypeCatalog& catalog) {
  const bool is_edition = (file.edition != 0);
  if (file.has_extensions) {
    if (is_edition) {
      return "omnibuf: editions non-option extensions are not supported in " + file.name;
    }
    return "omnibuf: proto2 extensions are not supported in " + file.name;
  }
  const bool is_proto2 = !is_edition && (file.syntax.empty() || file.syntax == "proto2");
  for (const auto& m : file.message_types) {
    if (auto err = validate_message_tree(file.package, m, is_proto2, is_edition, catalog)) {
      return err;
    }
  }
  return std::nullopt;
}

void index_descriptor_tree(const std::string& source_file,
                           const std::string& proto_prefix,
                           const std::string& cpp_ns_prefix,
                           const std::string& local_cpp_prefix,
                           const std::string& opaque_chain_prefix,
                           const DescriptorProto& d,
                           bool is_proto2,
                           TypeCatalog& catalog) {
  const std::string full_proto =
      proto_prefix.empty() ? d.name : (proto_prefix + "." + d.name);
  if (d.map_entry) {
    MapEntryInfo info;
    for (const auto& f : d.fields) {
      if (f.number == 1) info.key_type = f.type;
      if (f.number == 2) {
        info.val_type = f.type;
        info.val_type_name = trim_leading_dot(f.type_name);
      }
    }
    catalog.map_entries[full_proto] = std::move(info);
    return;
  }

  const std::string s_name = sanitize_basic_ident(d.name);
  const std::string local_path =
      local_cpp_prefix.empty() ? s_name : (local_cpp_prefix + "::" + s_name);
  const std::string cpp_qual =
      cpp_ns_prefix.empty() ? ("::" + local_path) : ("::" + cpp_ns_prefix + "::" + local_path);
  const std::string opaque_chain =
      opaque_chain_prefix.empty() ? s_name : safe_join_ident(safe_join_ident(opaque_chain_prefix, "_"), s_name);
  const std::string opaque_ident = "Opaque" + opaque_chain;
  const std::string opaque_qual =
      cpp_ns_prefix.empty() ? ("::" + opaque_ident) : ("::" + cpp_ns_prefix + "::" + opaque_ident);
  const std::string view_ident = opaque_chain + "View";
  const std::string view_qual =
      cpp_ns_prefix.empty() ? ("::" + view_ident) : ("::" + cpp_ns_prefix + "::" + view_ident);
  const std::string borrowed_ident = opaque_chain + "Borrowed";
  const std::string borrowed_qual =
      cpp_ns_prefix.empty() ? ("::" + borrowed_ident)
                            : ("::" + cpp_ns_prefix + "::" + borrowed_ident);

  catalog.messages[full_proto] = MessageRecord{
      .full_proto_name = full_proto,
      .source_file = source_file,
      .cpp_qualified = cpp_qual,
      .cpp_local_path = local_path,
      .struct_ident = s_name,
      .opaque_qualified = opaque_qual,
      .opaque_ident = opaque_ident,
      .view_qualified = view_qual,
      .view_ident = view_ident,
      .borrowed_qualified = borrowed_qual,
      .borrowed_ident = borrowed_ident,
      .desc = &d,
      .is_proto2 = is_proto2,
  };

  for (const auto& e : d.enum_types) {
    const std::string e_proto = full_proto + "." + e.name;
    const std::string e_cpp = cpp_qual + "::" + sanitize_basic_ident(e.name);
    catalog.enum_cpp_names[e_proto] = e_cpp;
    catalog.enums[e_proto] = EnumRecord{
        .cpp_name = e_cpp,
        .desc = &e,
        .is_closed = is_proto2 || e.is_closed,
    };
  }
  for (const auto& nested : d.nested_types) {
    index_descriptor_tree(source_file, full_proto, cpp_ns_prefix, local_path, opaque_chain, nested,
                          is_proto2, catalog);
  }
}

TypeCatalog build_catalog(const CodeGeneratorRequest& req) {
  TypeCatalog catalog;
  for (const auto& file : req.proto_files) {
    const std::string cpp_ns = proto_package_to_cpp_ns(file.package);
    const bool is_edition = (file.edition != 0);
    const bool is_proto2 = !is_edition && (file.syntax.empty() || file.syntax == "proto2");
    for (const auto& e : file.enum_types) {
      const std::string e_proto =
          file.package.empty() ? e.name : (file.package + "." + e.name);
      const std::string e_ident = sanitize_basic_ident(e.name);
      const std::string e_cpp =
          cpp_ns.empty() ? ("::" + e_ident) : ("::" + cpp_ns + "::" + e_ident);
      catalog.enum_cpp_names[e_proto] = e_cpp;
      catalog.enums[e_proto] = EnumRecord{
          .cpp_name = e_cpp,
          .desc = &e,
          .is_closed = is_proto2 || e.is_closed,
      };
    }
    for (const auto& m : file.message_types) {
      index_descriptor_tree(file.name, file.package, cpp_ns, "", "", m, is_proto2, catalog);
    }
  }
  return catalog;
}

std::string resolve_cpp_message(std::string_view type_name, const TypeCatalog& catalog) {
  const std::string clean = trim_leading_dot(type_name);
  auto it = catalog.messages.find(clean);
  if (it != catalog.messages.end()) return it->second.cpp_qualified;
  return "::" + proto_package_to_cpp_ns(clean);
}

std::string resolve_cpp_opaque(std::string_view type_name, const TypeCatalog& catalog) {
  const std::string clean = trim_leading_dot(type_name);
  auto it = catalog.messages.find(clean);
  if (it != catalog.messages.end()) return it->second.opaque_qualified;
  const size_t dot = clean.rfind('.');
  if (dot == std::string::npos) return "::Opaque" + sanitize_basic_ident(clean);
  return "::" + proto_package_to_cpp_ns(clean.substr(0, dot)) + "::Opaque" +
         sanitize_basic_ident(clean.substr(dot + 1));
}

std::string resolve_cpp_view(std::string_view type_name, const TypeCatalog& catalog) {
  const std::string clean = trim_leading_dot(type_name);
  auto it = catalog.messages.find(clean);
  if (it != catalog.messages.end()) return it->second.view_qualified;
  const size_t dot = clean.rfind('.');
  if (dot == std::string::npos) return "::" + sanitize_basic_ident(clean) + "View";
  return "::" + proto_package_to_cpp_ns(clean.substr(0, dot)) + "::" +
         sanitize_basic_ident(clean.substr(dot + 1)) + "View";
}

std::string resolve_cpp_borrowed(std::string_view type_name, const TypeCatalog& catalog) {
  const std::string clean = trim_leading_dot(type_name);
  auto it = catalog.messages.find(clean);
  if (it != catalog.messages.end()) return it->second.borrowed_qualified;
  const size_t dot = clean.rfind('.');
  if (dot == std::string::npos) return "::" + sanitize_basic_ident(clean) + "Borrowed";
  return "::" + proto_package_to_cpp_ns(clean.substr(0, dot)) + "::" +
         sanitize_basic_ident(clean.substr(dot + 1)) + "Borrowed";
}

std::string resolve_cpp_enum(std::string_view type_name, const TypeCatalog& catalog) {
  const std::string clean = trim_leading_dot(type_name);
  auto it = catalog.enum_cpp_names.find(clean);
  if (it != catalog.enum_cpp_names.end()) return it->second;
  return "::" + proto_package_to_cpp_ns(clean);
}

std::string scalar_cpp_type_for_kind(FieldType type,
                                     std::string_view type_name,
                                     const TypeCatalog& catalog) {
  switch (type) {
    case FieldType::Uint32:
    case FieldType::Fixed32:
      return "uint32_t";
    case FieldType::Uint64:
    case FieldType::Fixed64:
      return "uint64_t";
    case FieldType::Int32:
    case FieldType::Sint32:
    case FieldType::Sfixed32:
      return "int32_t";
    case FieldType::Int64:
    case FieldType::Sint64:
    case FieldType::Sfixed64:
      return "int64_t";
    case FieldType::Float:
      return "float";
    case FieldType::Double:
      return "double";
    case FieldType::Bool:
      return "bool";
    case FieldType::String:
      return "std::string";
    case FieldType::Bytes:
      return "std::vector<uint8_t>";
    case FieldType::Enum:
      return resolve_cpp_enum(type_name, catalog);
    case FieldType::Message:
      return resolve_cpp_message(type_name, catalog);
    default:
      return "void";
  }
}

std::string borrowed_scalar_cpp_type_for_kind(FieldType type,
                                              std::string_view type_name,
                                              const TypeCatalog& catalog) {
  switch (type) {
    case FieldType::String:
      return "std::string_view";
    case FieldType::Bytes:
      return "std::span<const uint8_t>";
    case FieldType::Message:
      return resolve_cpp_borrowed(type_name, catalog);
    default:
      return scalar_cpp_type_for_kind(type, type_name, catalog);
  }
}

std::string borrowed_scalar_cpp_type(const FieldDescriptorProto& f, const TypeCatalog& catalog) {
  return borrowed_scalar_cpp_type_for_kind(f.type, f.type_name, catalog);
}

std::string borrowed_map_cpp_type(const MapEntryInfo& info, const TypeCatalog& catalog) {
  const std::string k_cpp = borrowed_scalar_cpp_type_for_kind(info.key_type, "", catalog);
  const std::string v_cpp =
      borrowed_scalar_cpp_type_for_kind(info.val_type, info.val_type_name, catalog);
  return "std::map<" + k_cpp + ", " + v_cpp + ">";
}

std::string scalar_cpp_type(const FieldDescriptorProto& f, const TypeCatalog& catalog) {
  return scalar_cpp_type_for_kind(f.type, f.type_name, catalog);
}

const EnumDescriptorProto* find_enum_desc(const FieldDescriptorProto& f,
                                          const TypeCatalog& catalog) {
  if (f.type != FieldType::Enum) return nullptr;
  auto it = catalog.enums.find(trim_leading_dot(f.type_name));
  return (it != catalog.enums.end()) ? it->second.desc : nullptr;
}

omnibuf::proto::ScalarValue resolve_field_default(const FieldDescriptorProto& f,
                                                  const TypeCatalog& catalog) {
  auto res = omnibuf::proto::parse_scalar_default(f, find_enum_desc(f, catalog));
  if (res) {
    return std::move(res.value());
  }
  return omnibuf::proto::DynamicMessage::default_scalar(f.type);
}

std::string format_hex_u32(uint32_t v) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "0x%08Xu", v);
  return std::string(buf);
}

std::string format_hex_u64(uint64_t v) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "0x%016llXULL", static_cast<unsigned long long>(v));
  return std::string(buf);
}

std::string default_fn_name(const FieldDescriptorProto& f) {
  return safe_join_ident("default_", f.name);
}

std::string default_view_fn_name(const FieldDescriptorProto& f) {
  return safe_join_ident(default_fn_name(f), "_view");
}

bool has_nonempty_seq_default(const FieldDescriptorProto& f, const TypeCatalog& catalog) {
  if (f.type == FieldType::String) {
    const auto val = resolve_field_default(f, catalog);
    return !std::get<std::string>(val).empty();
  }
  if (f.type == FieldType::Bytes) {
    const auto val = resolve_field_default(f, catalog);
    return !std::get<std::vector<uint8_t>>(val).empty();
  }
  return false;
}

std::string scalar_default_literal(const FieldDescriptorProto& f, const TypeCatalog& catalog) {
  const auto val = resolve_field_default(f, catalog);
  switch (f.type) {
    case FieldType::Bool:
      return std::get<bool>(val) ? "true" : "false";
    case FieldType::Int32:
    case FieldType::Sint32:
    case FieldType::Sfixed32: {
      const int32_t v = std::get<int32_t>(val);
      if (v == std::numeric_limits<int32_t>::min()) return "(-2147483647 - 1)";
      return std::to_string(v);
    }
    case FieldType::Int64:
    case FieldType::Sint64:
    case FieldType::Sfixed64: {
      const int64_t v = std::get<int64_t>(val);
      if (v == std::numeric_limits<int64_t>::min()) return "(-9223372036854775807LL - 1)";
      return std::to_string(v) + "LL";
    }
    case FieldType::Uint32:
    case FieldType::Fixed32:
      return std::to_string(std::get<uint32_t>(val)) + "u";
    case FieldType::Uint64:
    case FieldType::Fixed64:
      return std::to_string(std::get<uint64_t>(val)) + "ULL";
    case FieldType::Float: {
      const uint32_t bits = omnibuf::float32_to_bits(std::get<float>(val));
      if (bits == 0u) return "0.0f";
      return "::omnibuf::bits_to_float32(" + format_hex_u32(bits) + ")";
    }
    case FieldType::Double: {
      const uint64_t bits = omnibuf::float64_to_bits(std::get<double>(val));
      if (bits == 0ULL) return "0.0";
      return "::omnibuf::bits_to_float64(" + format_hex_u64(bits) + ")";
    }
    case FieldType::Enum: {
      const int32_t v = std::get<int32_t>(val);
      const std::string num =
          (v == std::numeric_limits<int32_t>::min()) ? "(-2147483647 - 1)" : std::to_string(v);
      return "static_cast<" + resolve_cpp_enum(f.type_name, catalog) + ">(" + num + ")";
    }
    case FieldType::String:
    case FieldType::Bytes:
      return "{}";
    default:
      return "0";
  }
}

void emit_struct_default_helpers(std::ostringstream& out,
                                 const FieldDescriptorProto& f,
                                 const TypeCatalog& catalog,
                                 std::string_view indent) {
  if (f.label == FieldLabel::Repeated || f.type == FieldType::Message) return;
  const std::string def_fn = default_fn_name(f);
  if (f.type == FieldType::String) {
    const std::string def_view_fn = default_view_fn_name(f);
    const auto val = resolve_field_default(f, catalog);
    const auto& s = std::get<std::string>(val);
    if (s.empty()) {
      out << indent << "[[nodiscard]] static constexpr std::string_view " << def_view_fn
          << "() noexcept { return std::string_view{}; }\n";
      out << indent << "[[nodiscard]] static std::string " << def_fn
          << "() { return std::string{}; }\n";
    } else {
      out << indent << "[[nodiscard]] static std::string_view " << def_view_fn
          << "() noexcept {\n";
      out << indent << "  static constexpr char kDef[" << s.size() << "] = {";
      for (size_t i = 0; i < s.size(); ++i) {
        if (i > 0) out << ", ";
        char bbuf[16];
        std::snprintf(bbuf, sizeof(bbuf), "0x%02X", static_cast<unsigned char>(s[i]));
        out << "static_cast<char>(" << bbuf << ")";
      }
      out << "};\n";
      out << indent << "  return std::string_view(kDef, sizeof(kDef));\n";
      out << indent << "}\n";
      out << indent << "[[nodiscard]] static std::string " << def_fn << "() {\n";
      out << indent << "  const auto sv = " << def_view_fn << "();\n";
      out << indent << "  return std::string(sv.data(), sv.size());\n";
      out << indent << "}\n";
    }
    return;
  }
  if (f.type == FieldType::Bytes) {
    const std::string def_view_fn = default_view_fn_name(f);
    const auto val = resolve_field_default(f, catalog);
    const auto& b = std::get<std::vector<uint8_t>>(val);
    if (b.empty()) {
      out << indent << "[[nodiscard]] static constexpr std::span<const uint8_t> " << def_view_fn
          << "() noexcept { return std::span<const uint8_t>{}; }\n";
      out << indent << "[[nodiscard]] static std::vector<uint8_t> " << def_fn
          << "() { return std::vector<uint8_t>{}; }\n";
    } else {
      out << indent << "[[nodiscard]] static std::span<const uint8_t> " << def_view_fn
          << "() noexcept {\n";
      out << indent << "  static constexpr std::array<uint8_t, " << b.size() << "> kDef = {";
      for (size_t i = 0; i < b.size(); ++i) {
        if (i > 0) out << ", ";
        char bbuf[16];
        std::snprintf(bbuf, sizeof(bbuf), "0x%02Xu", static_cast<unsigned int>(b[i]));
        out << bbuf;
      }
      out << "};\n";
      out << indent << "  return std::span<const uint8_t>(kDef);\n";
      out << indent << "}\n";
      out << indent << "[[nodiscard]] static std::vector<uint8_t> " << def_fn << "() {\n";
      out << indent << "  const auto sp = " << def_view_fn << "();\n";
      out << indent << "  return std::vector<uint8_t>(sp.begin(), sp.end());\n";
      out << indent << "}\n";
    }
    return;
  }
  out << indent << "[[nodiscard]] static constexpr " << scalar_cpp_type(f, catalog) << " "
      << def_fn << "() noexcept { return " << scalar_default_literal(f, catalog) << "; }\n";
}

void emit_delegating_default_helpers(std::ostringstream& out,
                                     const FieldDescriptorProto& f,
                                     const MessageRecord& rec,
                                     const TypeCatalog& catalog,
                                     std::string_view indent) {
  if (f.label == FieldLabel::Repeated || f.type == FieldType::Message) return;
  const std::string def_fn = default_fn_name(f);
  if (f.type == FieldType::String) {
    const std::string def_view_fn = default_view_fn_name(f);
    out << indent << "[[nodiscard]] static std::string_view " << def_view_fn
        << "() noexcept { return " << rec.cpp_qualified << "::" << def_view_fn << "(); }\n";
    out << indent << "[[nodiscard]] static std::string " << def_fn << "() { return "
        << rec.cpp_qualified << "::" << def_fn << "(); }\n";
    return;
  }
  if (f.type == FieldType::Bytes) {
    const std::string def_view_fn = default_view_fn_name(f);
    out << indent << "[[nodiscard]] static std::span<const uint8_t> " << def_view_fn
        << "() noexcept { return " << rec.cpp_qualified << "::" << def_view_fn << "(); }\n";
    out << indent << "[[nodiscard]] static std::vector<uint8_t> " << def_fn << "() { return "
        << rec.cpp_qualified << "::" << def_fn << "(); }\n";
    return;
  }
  out << indent << "[[nodiscard]] static constexpr " << scalar_cpp_type(f, catalog) << " "
      << def_fn << "() noexcept { return " << rec.cpp_qualified << "::" << def_fn << "(); }\n";
}

std::string wire_const_expr(FieldType t) {
  switch (t) {
    case FieldType::Uint32:
    case FieldType::Uint64:
      return "::omnibuf::WireUint";
    case FieldType::Enum:
    case FieldType::Int32:
    case FieldType::Sint32:
    case FieldType::Int64:
    case FieldType::Sint64:
      return "::omnibuf::WireSint";
    case FieldType::Bool:
      return "::omnibuf::WireBoolFalse";
    case FieldType::Fixed32:
      return "::omnibuf::WireFixed32";
    case FieldType::Sfixed32:
      return "::omnibuf::WireSfixed32";
    case FieldType::Float:
      return "::omnibuf::WireFloat32";
    case FieldType::Fixed64:
      return "::omnibuf::WireFixed64";
    case FieldType::Sfixed64:
      return "::omnibuf::WireSfixed64";
    case FieldType::Double:
      return "::omnibuf::WireFloat64";
    case FieldType::String:
      return "::omnibuf::WireString";
    case FieldType::Bytes:
      return "::omnibuf::WireBytes";
    case FieldType::Message:
      return "::omnibuf::WireSubMsg";
    default:
      return "::omnibuf::WireUint";
  }
}

uint8_t scalar_wire_const(FieldType t) {
  auto res = omnibuf::proto::proto_type_to_wire_type(t);
  return res ? res.value() : omnibuf::WireUint;
}

bool is_real_oneof_field(const FieldDescriptorProto& f) noexcept {
  return !f.proto3_optional && f.oneof_index.has_value();
}

bool is_explicit_optional_scalar(const FieldDescriptorProto& f, bool is_proto2) noexcept {
  if (f.label == FieldLabel::Repeated || f.type == FieldType::Message) return false;
  if (is_real_oneof_field(f)) return false;
  return f.proto3_optional || (is_proto2 && f.label == FieldLabel::Optional);
}

std::string map_cpp_type(const MapEntryInfo& info, const TypeCatalog& catalog) {
  const std::string k_cpp = scalar_cpp_type_for_kind(info.key_type, "", catalog);
  const std::string v_cpp = scalar_cpp_type_for_kind(info.val_type, info.val_type_name, catalog);
  return "std::map<" + k_cpp + ", " + v_cpp + ">";
}

struct RealOneofInfo {
  uint32_t oneof_index = 0;
  std::string raw_name;
  std::string enum_name;       // e.g. ActionCase
  std::string member_var;      // e.g. oneof_action_case_
  std::string case_fn_name;    // e.g. action_case
  std::string clear_fn_name;   // e.g. clear_action
  std::vector<size_t> field_indices;
};

struct MessagePlan {
  const MessageRecord* rec = nullptr;
  std::unordered_set<std::string> local_type_names;
  std::vector<std::string> field_idents;
  std::vector<bool> field_uses_box;  // for singular submessages (including oneof message branches)
  std::vector<RealOneofInfo> real_oneofs;
  std::unordered_map<uint32_t, size_t> oneof_idx_to_plan;
};

void collect_proto_refs(const DescriptorProto& d,
                        const TypeCatalog& catalog,
                        std::unordered_set<std::string>& refs) {
  for (const auto& f : d.fields) {
    if (f.type != FieldType::Message && f.type != FieldType::Enum) continue;
    const std::string target = trim_leading_dot(f.type_name);
    auto map_it = catalog.map_entries.find(target);
    if (map_it != catalog.map_entries.end()) {
      if (map_it->second.val_type == FieldType::Message ||
          map_it->second.val_type == FieldType::Enum) {
        refs.insert(map_it->second.val_type_name);
      }
    } else {
      refs.insert(target);
    }
  }
  for (const auto& nested : d.nested_types) {
    if (!nested.map_entry) {
      collect_proto_refs(nested, catalog, refs);
    }
  }
}

std::vector<const DescriptorProto*> topo_sort_siblings(
    const std::string& scope_prefix,
    const std::vector<DescriptorProto>& siblings,
    const TypeCatalog& catalog) {
  std::vector<const DescriptorProto*> items;
  std::unordered_map<std::string, size_t> full_to_idx;
  for (const auto& m : siblings) {
    if (m.map_entry) continue;
    const std::string full = scope_prefix.empty() ? m.name : (scope_prefix + "." + m.name);
    full_to_idx[full] = items.size();
    items.push_back(&m);
  }
  const size_t n = items.size();
  if (n <= 1) return items;

  std::vector<std::vector<size_t>> adj(n);
  std::vector<size_t> indeg(n, 0);

  for (size_t i = 0; i < n; ++i) {
    std::unordered_set<std::string> refs;
    collect_proto_refs(*items[i], catalog, refs);
    std::unordered_set<size_t> deps;
    for (const auto& ref : refs) {
      for (const auto& [sib_full, sib_idx] : full_to_idx) {
        if (sib_idx == i) continue;
        if (ref == sib_full ||
            (ref.size() > sib_full.size() && ref.rfind(sib_full + ".", 0) == 0)) {
          deps.insert(sib_idx);
        }
      }
    }
    for (size_t dep_idx : deps) {
      adj[dep_idx].push_back(i);
      ++indeg[i];
    }
  }

  std::vector<const DescriptorProto*> ordered;
  ordered.reserve(n);
  std::vector<bool> placed(n, false);
  while (ordered.size() < n) {
    size_t pick = n;
    for (size_t i = 0; i < n; ++i) {
      if (!placed[i] && indeg[i] == 0) {
        pick = i;
        break;
      }
    }
    if (pick == n) {
      for (size_t i = 0; i < n; ++i) {
        if (!placed[i]) {
          pick = i;
          break;
        }
      }
    }
    placed[pick] = true;
    ordered.push_back(items[pick]);
    for (size_t nxt : adj[pick]) {
      if (indeg[nxt] > 0) --indeg[nxt];
    }
  }
  return ordered;
}

MessagePlan build_message_plan(const MessageRecord& rec,
                               const TypeCatalog& catalog,
                               const std::unordered_set<std::string>& defined_messages) {
  MessagePlan plan;
  plan.rec = &rec;
  const DescriptorProto& msg = *rec.desc;

  plan.local_type_names.insert(rec.struct_ident);
  for (const auto& e : msg.enum_types) {
    plan.local_type_names.insert(sanitize_basic_ident(e.name));
  }
  for (const auto& nested : msg.nested_types) {
    if (!nested.map_entry) {
      plan.local_type_names.insert(sanitize_basic_ident(nested.name));
    }
  }

  // First reserve oneof enum names so field idents never collide with them either.
  std::unordered_map<uint32_t, std::vector<size_t>> oneof_fields;
  for (size_t i = 0; i < msg.fields.size(); ++i) {
    const auto& f = msg.fields[i];
    if (is_real_oneof_field(f)) {
      oneof_fields[*f.oneof_index].push_back(i);
    }
  }

  std::unordered_set<std::string> used_members = plan.local_type_names;

  for (uint32_t oi = 0; oi < msg.oneof_decls.size(); ++oi) {
    auto it = oneof_fields.find(oi);
    if (it == oneof_fields.end()) continue;
    RealOneofInfo info;
    info.oneof_index = oi;
    info.raw_name = msg.oneof_decls[oi].name;
    info.enum_name =
        deduplicate_ident(to_pascal_case(info.raw_name) + "Case", plan.local_type_names);
    plan.local_type_names.insert(info.enum_name);
    used_members.insert(info.enum_name);
    const std::string oneof_base = sanitize_basic_ident(info.raw_name);
    info.member_var = deduplicate_ident(
        safe_join_ident(safe_join_ident("oneof_", oneof_base), "_case_"), used_members);
    used_members.insert(info.member_var);
    info.case_fn_name = deduplicate_ident(safe_join_ident(oneof_base, "_case"), used_members);
    used_members.insert(info.case_fn_name);
    info.clear_fn_name = deduplicate_ident(safe_join_ident("clear_", oneof_base), used_members);
    used_members.insert(info.clear_fn_name);
    info.field_indices = std::move(it->second);
    plan.oneof_idx_to_plan[oi] = plan.real_oneofs.size();
    plan.real_oneofs.push_back(std::move(info));
  }

  plan.field_idents.resize(msg.fields.size());
  plan.field_uses_box.assign(msg.fields.size(), false);

  for (const auto& f : msg.fields) {
    if (f.label != FieldLabel::Repeated && f.type != FieldType::Message) {
      used_members.insert(default_fn_name(f));
      used_members.insert(safe_join_ident("get_", f.name));
      if (f.type == FieldType::String || f.type == FieldType::Bytes) {
        used_members.insert(default_view_fn_name(f));
        used_members.insert(safe_join_ident(safe_join_ident("get_", f.name), "_view"));
      }
      if (is_explicit_optional_scalar(f, rec.is_proto2) || is_real_oneof_field(f)) {
        used_members.insert(safe_join_ident("has_", f.name));
      }
    }
  }

  for (size_t i = 0; i < msg.fields.size(); ++i) {
    const auto& f = msg.fields[i];
    std::string ident = sanitize_field_ident(f.name, used_members);
    used_members.insert(ident);
    plan.field_idents[i] = std::move(ident);

    if (f.type == FieldType::Message && f.label != FieldLabel::Repeated) {
      const std::string target = trim_leading_dot(f.type_name);
      if (!catalog.map_entries.contains(target)) {
        // Use Box<SubT> whenever SubT is not yet completely defined (self or mutual recursion).
        if (!defined_messages.contains(target)) {
          plan.field_uses_box[i] = true;
        }
      }
    }
  }

  return plan;
}

void emit_enum(std::ostringstream& out, const EnumDescriptorProto& e, std::string_view indent) {
  out << indent << "enum class " << sanitize_basic_ident(e.name) << " : int32_t {\n";
  for (const auto& v : e.values) {
    if (v.number == std::numeric_limits<int32_t>::min()) {
      out << indent << "  " << sanitize_basic_ident(v.name) << " = (-2147483647 - 1),\n";
    } else {
      out << indent << "  " << sanitize_basic_ident(v.name) << " = " << v.number << ",\n";
    }
  }
  out << indent << "};\n\n";
}

bool is_flat_leaf_message(const DescriptorProto& msg, const MessagePlan& plan) {
  if (!plan.real_oneofs.empty()) {
    return false;
  }
  for (const auto& f : msg.fields) {
    if (f.label == FieldLabel::Repeated || f.type == FieldType::Message) {
      return false;
    }
  }
  return !msg.fields.empty();
}

size_t field_max_fixed_wire_bytes(const FieldDescriptorProto& f) {
  const uint64_t fnum = f.number;
  switch (f.type) {
    case FieldType::Bool: {
      const uint64_t tag = (fnum << 4) | omnibuf::WireBoolTrue;
      return omnibuf::varint_size(tag);
    }
    case FieldType::Fixed32:
    case FieldType::Sfixed32:
    case FieldType::Float: {
      const uint64_t tag = (fnum << 4) | scalar_wire_const(f.type);
      return omnibuf::varint_size(tag) + 4u;
    }
    case FieldType::Fixed64:
    case FieldType::Sfixed64:
    case FieldType::Double: {
      const uint64_t tag = (fnum << 4) | scalar_wire_const(f.type);
      return omnibuf::varint_size(tag) + 8u;
    }
    default: {
      const uint64_t tag = (fnum << 4) | scalar_wire_const(f.type);
      return omnibuf::varint_size(tag) + 9u;
    }
  }
}

void emit_flat_leaf_ptr_range(std::ostringstream& out,
                              const DescriptorProto& msg,
                              const MessagePlan& plan,
                              bool is_proto2,
                              size_t begin_idx,
                              size_t end_idx,
                              std::string_view p_var,
                              std::string_view indent) {
  for (size_t i = begin_idx; i < end_idx; ++i) {
    const auto& f = msg.fields[i];
    const bool is_opt = is_explicit_optional_scalar(f, is_proto2);
    const std::string member = "this->" + plan.field_idents[i];
    const std::string val_expr = is_opt ? ("(*" + member + ")") : member;
    const std::string ind = is_opt ? (std::string(indent) + "  ") : std::string(indent);
    if (is_opt) {
      out << indent << "if (" << member << ".has_value()) {\n";
    }
    const uint64_t fnum = f.number;
    switch (f.type) {
      case FieldType::Uint32:
      case FieldType::Uint64: {
        const uint64_t tag = (fnum << 4) | omnibuf::WireUint;
        out << ind << p_var << " = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(" << p_var
            << ");\n";
        out << ind << p_var << " = ::omnibuf::write_varint_raw(" << p_var
            << ", static_cast<uint64_t>(" << val_expr << "));\n";
        break;
      }
      case FieldType::Int32:
      case FieldType::Sint32:
      case FieldType::Int64:
      case FieldType::Sint64: {
        const uint64_t tag = (fnum << 4) | omnibuf::WireSint;
        out << ind << p_var << " = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(" << p_var
            << ");\n";
        out << ind << p_var << " = ::omnibuf::write_varint_raw(" << p_var
            << ", ::omnibuf::encode_zigzag(static_cast<int64_t>(" << val_expr << ")));\n";
        break;
      }
      case FieldType::Enum: {
        const uint64_t tag = (fnum << 4) | omnibuf::WireSint;
        out << ind << p_var << " = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(" << p_var
            << ");\n";
        out << ind << p_var << " = ::omnibuf::write_varint_raw(" << p_var
            << ", ::omnibuf::encode_zigzag(static_cast<int64_t>(static_cast<int32_t>(" << val_expr
            << "))));\n";
        break;
      }
      case FieldType::Bool: {
        const uint64_t tag_false = (fnum << 4) | omnibuf::WireBoolFalse;
        const uint64_t tag_true = (fnum << 4) | omnibuf::WireBoolTrue;
        if (omnibuf::varint_size(tag_true) == 1) {
          out << ind << "*" << p_var << "++ = static_cast<uint8_t>(((" << val_expr << " ? "
              << tag_true << "u : " << tag_false << "u) << 1) | 1u);\n";
        } else {
          out << ind << p_var << " = " << val_expr << " ? ::omnibuf::write_const_varint_raw<"
              << tag_true << "ULL>(" << p_var << ") : ::omnibuf::write_const_varint_raw<"
              << tag_false << "ULL>(" << p_var << ");\n";
        }
        break;
      }
      case FieldType::Fixed32:
      case FieldType::Sfixed32:
      case FieldType::Float: {
        const uint64_t tag = (fnum << 4) | scalar_wire_const(f.type);
        out << ind << p_var << " = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(" << p_var
            << ");\n";
        if (f.type == FieldType::Float) {
          out << ind << "::omnibuf::write_u32_le(" << p_var << ", ::omnibuf::float32_to_bits("
              << val_expr << "));\n";
        } else {
          out << ind << "::omnibuf::write_u32_le(" << p_var << ", static_cast<uint32_t>("
              << val_expr << "));\n";
        }
        out << ind << p_var << " += 4;\n";
        break;
      }
      case FieldType::Fixed64:
      case FieldType::Sfixed64:
      case FieldType::Double: {
        const uint64_t tag = (fnum << 4) | scalar_wire_const(f.type);
        out << ind << p_var << " = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(" << p_var
            << ");\n";
        if (f.type == FieldType::Double) {
          out << ind << "::omnibuf::write_u64_le(" << p_var << ", ::omnibuf::float64_to_bits("
              << val_expr << "));\n";
        } else {
          out << ind << "::omnibuf::write_u64_le(" << p_var << ", static_cast<uint64_t>("
              << val_expr << "));\n";
        }
        out << ind << p_var << " += 8;\n";
        break;
      }
      case FieldType::String: {
        const uint64_t tag = (fnum << 4) | omnibuf::WireString;
        out << ind << p_var << " = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(" << p_var
            << ");\n";
        out << ind << p_var << " = ::omnibuf::write_utf8_len_bytes_raw(" << p_var << ", ("
            << val_expr << ").data(), (" << val_expr << ").size());\n";
        out << ind << "if (" << p_var
            << " == nullptr) [[unlikely]] return \"omnibuf: invalid UTF-8 in WireString\";\n";
        break;
      }
      case FieldType::Bytes: {
        const uint64_t tag = (fnum << 4) | omnibuf::WireBytes;
        out << ind << p_var << " = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(" << p_var
            << ");\n";
        out << ind << p_var << " = ::omnibuf::write_varint_raw(" << p_var << ", (" << val_expr
            << ").size());\n";
        out << ind << "if (!(" << val_expr << ").empty()) {\n";
        out << ind << "  std::memcpy(" << p_var << ", (" << val_expr << ").data(), (" << val_expr
            << ").size());\n";
        out << ind << "  " << p_var << " += (" << val_expr << ").size();\n";
        out << ind << "}\n";
        break;
      }
      default:
        break;
    }
    if (is_opt) {
      out << indent << "}\n";
    }
  }
}

void emit_try_encode_scalar_value_fast(std::ostringstream& out,
                                       const FieldDescriptorProto& f,
                                       std::string_view val_expr,
                                       std::string_view w_var,
                                       std::string_view indent) {
  const uint32_t fnum = f.number;
  switch (f.type) {
    case FieldType::Uint32:
    case FieldType::Uint64:
      out << indent << w_var << ".write_tagged_varint<" << fnum
          << "u, ::omnibuf::WireUint>(static_cast<uint64_t>(" << val_expr << "));\n";
      break;
    case FieldType::Int32:
    case FieldType::Sint32:
    case FieldType::Int64:
    case FieldType::Sint64:
      out << indent << w_var << ".write_tagged_varint<" << fnum
          << "u, ::omnibuf::WireSint>(::omnibuf::encode_zigzag(static_cast<int64_t>(" << val_expr
          << ")));\n";
      break;
    case FieldType::Enum:
      out << indent << w_var << ".write_tagged_varint<" << fnum
          << "u, ::omnibuf::WireSint>(::omnibuf::encode_zigzag(static_cast<int64_t>(static_cast<int32_t>("
          << val_expr << "))));\n";
      break;
    case FieldType::Bool:
      out << indent << w_var << ".write_tagged_bool<" << fnum << "u>(" << val_expr << ");\n";
      break;
    case FieldType::Fixed32:
      out << indent << w_var << ".write_tagged_u32<" << fnum << "u, ::omnibuf::WireFixed32>("
          << val_expr << ");\n";
      break;
    case FieldType::Sfixed32:
      out << indent << w_var << ".write_tagged_u32<" << fnum
          << "u, ::omnibuf::WireSfixed32>(static_cast<uint32_t>(" << val_expr << "));\n";
      break;
    case FieldType::Float:
      out << indent << w_var << ".write_tagged_u32<" << fnum
          << "u, ::omnibuf::WireFloat32>(::omnibuf::float32_to_bits(" << val_expr << "));\n";
      break;
    case FieldType::Fixed64:
      out << indent << w_var << ".write_tagged_u64<" << fnum << "u, ::omnibuf::WireFixed64>("
          << val_expr << ");\n";
      break;
    case FieldType::Sfixed64:
      out << indent << w_var << ".write_tagged_u64<" << fnum
          << "u, ::omnibuf::WireSfixed64>(static_cast<uint64_t>(" << val_expr << "));\n";
      break;
    case FieldType::Double:
      out << indent << w_var << ".write_tagged_u64<" << fnum
          << "u, ::omnibuf::WireFloat64>(::omnibuf::float64_to_bits(" << val_expr << "));\n";
      break;
    case FieldType::String:
      out << indent << "if (!::omnibuf::is_valid_utf8(" << val_expr << ")) [[unlikely]] {\n";
      out << indent << "  return \"omnibuf: invalid UTF-8 in WireString\";\n";
      out << indent << "}\n";
      out << indent << w_var << ".write_tagged_bytes_noalias<" << fnum
          << "u, ::omnibuf::WireString>((" << val_expr << ").data(), (" << val_expr
          << ").size());\n";
      break;
    case FieldType::Bytes:
      out << indent << w_var << ".write_tagged_bytes_noalias<" << fnum
          << "u, ::omnibuf::WireBytes>((" << val_expr << ").data(), (" << val_expr
          << ").size());\n";
      break;
    default:
      break;
  }
}

void emit_try_encode_field_fast(std::ostringstream& out,
                                const FieldDescriptorProto& f,
                                std::string_view member_expr,
                                bool is_optional_scalar,
                                std::string_view oneof_guard_expr,
                                const TypeCatalog& catalog,
                                std::string_view w_var,
                                std::string_view depth_expr,
                                std::string_view check_large_expr,
                                std::string_view indent) {
  const uint32_t fnum = f.number;
  const bool is_repeated = (f.label == FieldLabel::Repeated);

  if (!oneof_guard_expr.empty()) {
    out << indent << "if (" << oneof_guard_expr << ") {\n";
    const std::string inner_indent = std::string(indent) + "  ";
    if (f.type == FieldType::Message) {
      out << inner_indent << "if (" << member_expr << ".has_value()) {\n";
      out << inner_indent << "  if ((" << depth_expr
          << ") + 1 > ::omnibuf::MAX_CONTAINER_DEPTH) [[unlikely]] {\n";
      out << inner_indent << "    return \"omnibuf: max nesting depth exceeded\";\n";
      out << inner_indent << "  }\n";
      out << inner_indent << "  " << w_var << ".write_tag_const<" << fnum
          << "u, ::omnibuf::WireSubMsg>();\n";
      out << inner_indent << "  if (!(" << check_large_expr << ")) [[likely]] {\n";
      out << inner_indent << "    if (const char* err = " << member_expr
          << "->try_marshal_omnibuf_submsg_fast(" << w_var << ", (" << depth_expr
          << ") + 1)) [[unlikely]] return err;\n";
      out << inner_indent << "  } else {\n";
      out << inner_indent << "    const size_t body_hint = " << member_expr
          << "->min_wire_size((" << depth_expr << ") + 1);\n";
      out << inner_indent << "    const bool use_4b = body_hint > 16383u;\n";
      out << inner_indent << "    const size_t len_pos = " << w_var
          << ".reserve_len_hint(body_hint);\n";
      out << inner_indent << "    if (const char* err = " << member_expr
          << "->try_marshal_omnibuf_fast(" << w_var << ", (" << depth_expr
          << ") + 1, use_4b)) [[unlikely]] return err;\n";
      out << inner_indent << "    " << w_var << ".backpatch_len_hint(len_pos, use_4b);\n";
      out << inner_indent << "  }\n";
      out << inner_indent << "}\n";
    } else {
      emit_try_encode_scalar_value_fast(out, f, member_expr, w_var, inner_indent);
    }
    out << indent << "}\n";
    return;
  }

  if (f.type == FieldType::Message) {
    const std::string target = trim_leading_dot(f.type_name);
    auto map_it = catalog.map_entries.find(target);
    if (map_it != catalog.map_entries.end()) {
      const auto& mi = map_it->second;
      out << indent << "if ((" << depth_expr
          << ") + 1 > ::omnibuf::MAX_CONTAINER_DEPTH) [[unlikely]] {\n";
      out << indent << "  return \"omnibuf: max nesting depth exceeded\";\n";
      out << indent << "}\n";
      out << indent << w_var << ".write_tag_const<" << fnum << "u, ::omnibuf::WireMap>();\n";
      if (mi.val_type == FieldType::Message) {
        out << indent << "if (const char* err = ::omnibuf::try_encode_submsg_map<"
            << wire_const_expr(mi.key_type) << ">(" << w_var << ", " << member_expr
            << ", [&](::omnibuf::FastWriter& sw, const auto& sv) {\n";
        out << indent << "  return sv.try_marshal_omnibuf_fast(sw, (" << depth_expr
            << ") + 2, " << check_large_expr << ");\n";
        out << indent << "})) [[unlikely]] return err;\n";
      } else {
        out << indent << "if (const char* err = ::omnibuf::try_encode_scalar_map<"
            << wire_const_expr(mi.key_type) << ", " << wire_const_expr(mi.val_type) << ">(" << w_var
            << ", " << member_expr << ")) [[unlikely]] return err;\n";
      }
      return;
    }
    if (is_repeated) {
      out << indent << "{\n";
      out << indent << "  if ((" << depth_expr
          << ") + 1 > ::omnibuf::MAX_CONTAINER_DEPTH) [[unlikely]] {\n";
      out << indent << "    return \"omnibuf: max nesting depth exceeded\";\n";
      out << indent << "  }\n";
      out << indent << "  " << w_var << ".write_tag_const<" << fnum
          << "u, ::omnibuf::WireArray>();\n";
      out << indent << "  if (!(" << check_large_expr << ")) [[likely]] {\n";
      out << indent << "    const size_t len_pos = " << w_var << ".reserve_len_2b();\n";
      out << indent << "    " << w_var << ".write_byte(::omnibuf::WireSubMsg);\n";
      out << indent << "    " << w_var << ".write_varint(" << member_expr << ".size());\n";
      out << indent << "    for (const auto& elem : " << member_expr << ") {\n";
      out << indent << "      if (const char* err = elem.try_marshal_omnibuf_submsg_fast(" << w_var
          << ", (" << depth_expr << ") + 2)) [[unlikely]] return err;\n";
      out << indent << "    }\n";
      out << indent << "    " << w_var << ".backpatch_len(len_pos);\n";
      out << indent << "  } else {\n";
      out << indent << "    size_t arr_hint = 2u;\n";
      out << indent << "    for (const auto& elem : " << member_expr << ") {\n";
      out << indent << "      const size_t eh = elem.min_wire_size((" << depth_expr << ") + 2);\n";
      out << indent << "      arr_hint += (eh > 16383u ? 4u : 2u) + eh;\n";
      out << indent << "      if (arr_hint > 16383u) break;\n";
      out << indent << "    }\n";
      out << indent << "    const bool arr_4b = arr_hint > 16383u;\n";
      out << indent << "    const size_t len_pos = " << w_var << ".reserve_len_hint(arr_hint);\n";
      out << indent << "    " << w_var << ".write_byte(::omnibuf::WireSubMsg);\n";
      out << indent << "    " << w_var << ".write_varint(" << member_expr << ".size());\n";
      out << indent << "    for (const auto& elem : " << member_expr << ") {\n";
      out << indent << "      const size_t elem_hint = arr_4b ? elem.min_wire_size(("
          << depth_expr << ") + 2) : 0u;\n";
      out << indent << "      const bool elem_4b = elem_hint > 16383u;\n";
      out << indent << "      const size_t elem_pos = " << w_var
          << ".reserve_len_hint(elem_hint);\n";
      out << indent << "      if (const char* err = elem.try_marshal_omnibuf_fast(" << w_var
          << ", (" << depth_expr << ") + 2, elem_4b)) [[unlikely]] return err;\n";
      out << indent << "      " << w_var << ".backpatch_len_hint(elem_pos, elem_4b);\n";
      out << indent << "    }\n";
      out << indent << "    " << w_var << ".backpatch_len_hint(len_pos, arr_4b);\n";
      out << indent << "  }\n";
      out << indent << "}\n";
      return;
    }
    out << indent << "if (" << member_expr << ".has_value()) {\n";
    out << indent << "  if ((" << depth_expr
        << ") + 1 > ::omnibuf::MAX_CONTAINER_DEPTH) [[unlikely]] {\n";
    out << indent << "    return \"omnibuf: max nesting depth exceeded\";\n";
    out << indent << "  }\n";
    out << indent << "  " << w_var << ".write_tag_const<" << fnum
        << "u, ::omnibuf::WireSubMsg>();\n";
    out << indent << "  if (!(" << check_large_expr << ")) [[likely]] {\n";
    out << indent << "    if (const char* err = " << member_expr
        << "->try_marshal_omnibuf_submsg_fast(" << w_var << ", (" << depth_expr
        << ") + 1)) [[unlikely]] return err;\n";
    out << indent << "  } else {\n";
    out << indent << "    const size_t body_hint = " << member_expr << "->min_wire_size(("
        << depth_expr << ") + 1);\n";
    out << indent << "    const bool use_4b = body_hint > 16383u;\n";
    out << indent << "    const size_t len_pos = " << w_var << ".reserve_len_hint(body_hint);\n";
    out << indent << "    if (const char* err = " << member_expr
        << "->try_marshal_omnibuf_fast(" << w_var << ", (" << depth_expr
        << ") + 1, use_4b)) [[unlikely]] return err;\n";
    out << indent << "    " << w_var << ".backpatch_len_hint(len_pos, use_4b);\n";
    out << indent << "  }\n";
    out << indent << "}\n";
    return;
  }

  if (is_repeated) {
    out << indent << "if ((" << depth_expr
        << ") + 1 > ::omnibuf::MAX_CONTAINER_DEPTH) [[unlikely]] {\n";
    out << indent << "  return \"omnibuf: max nesting depth exceeded\";\n";
    out << indent << "}\n";
    out << indent << w_var << ".write_tag_const<" << fnum << "u, ::omnibuf::WireArray>();\n";
    switch (f.type) {
      case FieldType::String:
        out << indent << "if (const char* err = ::omnibuf::try_encode_string_arr(" << w_var
            << ", std::span<const std::string>(" << member_expr
            << "))) [[unlikely]] return err;\n";
        break;
      case FieldType::Bytes:
        out << indent << "::omnibuf::encode_bytes_arr(" << w_var
            << ", std::span<const std::vector<uint8_t>>(" << member_expr << "));\n";
        break;
      case FieldType::Bool:
        out << indent << "::omnibuf::encode_bool_arr(" << w_var << ", " << member_expr << ");\n";
        break;
      case FieldType::Uint32:
      case FieldType::Uint64:
        out << indent << "::omnibuf::encode_uint_arr(" << w_var << ", std::span<const "
            << scalar_cpp_type(f, catalog) << ">(" << member_expr << "));\n";
        break;
      case FieldType::Int32:
      case FieldType::Sint32:
      case FieldType::Int64:
      case FieldType::Sint64:
      case FieldType::Enum:
        out << indent << "::omnibuf::encode_sint_arr(" << w_var << ", std::span<const "
            << scalar_cpp_type(f, catalog) << ">(" << member_expr << "));\n";
        break;
      case FieldType::Fixed32:
        out << indent << "::omnibuf::encode_fixed32_arr(" << w_var
            << ", std::span<const uint32_t>(" << member_expr << "), ::omnibuf::WireFixed32);\n";
        break;
      case FieldType::Sfixed32:
        out << indent << "::omnibuf::encode_fixed32_arr(" << w_var
            << ", std::span<const int32_t>(" << member_expr << "), ::omnibuf::WireSfixed32);\n";
        break;
      case FieldType::Fixed64:
        out << indent << "::omnibuf::encode_fixed64_arr(" << w_var
            << ", std::span<const uint64_t>(" << member_expr << "), ::omnibuf::WireFixed64);\n";
        break;
      case FieldType::Sfixed64:
        out << indent << "::omnibuf::encode_fixed64_arr(" << w_var
            << ", std::span<const int64_t>(" << member_expr << "), ::omnibuf::WireSfixed64);\n";
        break;
      case FieldType::Float:
        out << indent << "::omnibuf::encode_float32_arr(" << w_var << ", " << member_expr << ");\n";
        break;
      case FieldType::Double:
        out << indent << "::omnibuf::encode_float64_arr(" << w_var << ", " << member_expr << ");\n";
        break;
      default:
        break;
    }
    return;
  }

  if (is_optional_scalar) {
    out << indent << "if (" << member_expr << ".has_value()) {\n";
    emit_try_encode_scalar_value_fast(out, f, "*" + std::string(member_expr), w_var,
                                      std::string(indent) + "  ");
    out << indent << "}\n";
    return;
  }

  emit_try_encode_scalar_value_fast(out, f, member_expr, w_var, indent);
}

void emit_clear_single_member(std::ostringstream& out,
                              const FieldDescriptorProto& f,
                              std::string_view ident,
                              bool is_optional_scalar,
                              const TypeCatalog& catalog,
                              std::string_view indent) {
  const bool is_repeated = (f.label == FieldLabel::Repeated);
  if (f.type == FieldType::Message) {
    const std::string target = trim_leading_dot(f.type_name);
    if (catalog.map_entries.contains(target) || is_repeated) {
      out << indent << ident << ".clear();\n";
    } else {
      out << indent << ident << ".reset();\n";
    }
  } else if (is_optional_scalar) {
    out << indent << ident << ".reset();\n";
  } else if (is_repeated) {
    out << indent << ident << ".clear();\n";
  } else if (f.type == FieldType::String || f.type == FieldType::Bytes) {
    if (has_nonempty_seq_default(f, catalog)) {
      out << indent << ident << " = " << default_fn_name(f) << "();\n";
    } else {
      out << indent << ident << ".clear();\n";
    }
  } else {
    out << indent << ident << " = " << scalar_default_literal(f, catalog) << ";\n";
  }
}

void emit_struct_declaration_recursive(std::ostringstream& out,
                                       const std::string& proto_prefix,
                                       const DescriptorProto& msg,
                                       const TypeCatalog& catalog,
                                       std::unordered_set<std::string>& defined_messages,
                                       std::vector<std::string>& pending_defined,
                                       std::vector<MessagePlan>& ordered_plans,
                                       std::string_view indent) {
  const std::string full_proto =
      proto_prefix.empty() ? msg.name : (proto_prefix + "." + msg.name);
  const MessageRecord& rec = catalog.messages.at(full_proto);

  out << indent << "struct " << rec.struct_ident << " {\n";
  const std::string inner = std::string(indent) + "  ";

  for (const auto& e : msg.enum_types) {
    emit_enum(out, e, inner);
  }

  const auto sorted_nested = topo_sort_siblings(full_proto, msg.nested_types, catalog);
  if (!sorted_nested.empty()) {
    for (const DescriptorProto* nm : sorted_nested) {
      out << inner << "struct " << sanitize_basic_ident(nm->name) << ";\n";
    }
    out << "\n";
    for (const DescriptorProto* nm : sorted_nested) {
      emit_struct_declaration_recursive(out, full_proto, *nm, catalog, defined_messages,
                                        pending_defined, ordered_plans, inner);
    }
  }

  MessagePlan plan = build_message_plan(rec, catalog, defined_messages);

  // Emit real oneof case enums
  for (const auto& ro : plan.real_oneofs) {
    out << inner << "enum class " << ro.enum_name << " : uint32_t {\n";
    out << inner << "  kNotSet = 0,\n";
    for (size_t fi : ro.field_indices) {
      out << inner << "  k" << to_pascal_case(msg.fields[fi].name) << " = "
          << msg.fields[fi].number << "u,\n";
    }
    out << inner << "};\n\n";
  }

  // Emit field members
  for (size_t i = 0; i < msg.fields.size(); ++i) {
    const auto& f = msg.fields[i];
    const std::string& ident = plan.field_idents[i];
    const bool is_repeated = (f.label == FieldLabel::Repeated);
    const bool is_opt_scalar = is_explicit_optional_scalar(f, rec.is_proto2);

    if (f.type == FieldType::Message) {
      const std::string target = trim_leading_dot(f.type_name);
      auto map_it = catalog.map_entries.find(target);
      if (map_it != catalog.map_entries.end()) {
        out << inner << map_cpp_type(map_it->second, catalog) << " " << ident << "{};\n";
      } else if (is_repeated) {
        out << inner << "std::vector<" << resolve_cpp_message(f.type_name, catalog) << "> " << ident
            << "{};\n";
      } else if (plan.field_uses_box[i]) {
        out << inner << "::omnibuf::Box<" << resolve_cpp_message(f.type_name, catalog) << "> "
            << ident << "{};\n";
      } else {
        out << inner << "std::optional<" << resolve_cpp_message(f.type_name, catalog) << "> "
            << ident << "{};\n";
      }
    } else if (is_repeated) {
      out << inner << "std::vector<" << scalar_cpp_type(f, catalog) << "> " << ident << "{};\n";
    } else if (is_opt_scalar) {
      out << inner << "std::optional<" << scalar_cpp_type(f, catalog) << "> " << ident << "{};\n";
    } else if (f.type == FieldType::String || f.type == FieldType::Bytes) {
      if (has_nonempty_seq_default(f, catalog)) {
        out << inner << scalar_cpp_type(f, catalog) << " " << ident << " = " << default_fn_name(f)
            << "();\n";
      } else {
        out << inner << scalar_cpp_type(f, catalog) << " " << ident << "{};\n";
      }
    } else {
      out << inner << scalar_cpp_type(f, catalog) << " " << ident << " = "
          << scalar_default_literal(f, catalog) << ";\n";
    }
  }

  for (const auto& ro : plan.real_oneofs) {
    out << inner << ro.enum_name << " " << ro.member_var << " = " << ro.enum_name << "::kNotSet;\n";
  }
  if (!msg.fields.empty() || !plan.real_oneofs.empty()) {
    out << "\n";
  }

  // Scalar and enum default helpers and value-resolving getters
  bool emitted_default_section = false;
  for (size_t i = 0; i < msg.fields.size(); ++i) {
    const auto& f = msg.fields[i];
    if (f.label == FieldLabel::Repeated || f.type == FieldType::Message) continue;
    emitted_default_section = true;
    const std::string& ident = plan.field_idents[i];
    const bool is_opt_scalar = is_explicit_optional_scalar(f, rec.is_proto2);
    const bool is_oneof = is_real_oneof_field(f);
    const std::string def_fn = default_fn_name(f);
    const std::string get_fn = safe_join_ident("get_", f.name);

    emit_struct_default_helpers(out, f, catalog, inner);
    if (is_opt_scalar) {
      out << inner << "[[nodiscard]] bool " << safe_join_ident("has_", f.name)
          << "() const noexcept { return this->" << ident << ".has_value(); }\n";
    }

    if (f.type == FieldType::String) {
      const std::string def_view_fn = default_view_fn_name(f);
      const std::string get_view_fn = safe_join_ident(get_fn, "_view");
      if (is_opt_scalar) {
        out << inner << "[[nodiscard]] std::string_view " << get_view_fn
            << "() const noexcept { return this->" << ident << ".has_value() ? std::string_view(*this->"
            << ident << ") : " << def_view_fn << "(); }\n";
        out << inner << "[[nodiscard]] std::string " << get_fn << "() const { return this->"
            << ident << ".has_value() ? *this->" << ident << " : " << def_fn << "(); }\n";
      } else if (is_oneof) {
        const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
        const std::string case_val = ro.enum_name + "::k" + to_pascal_case(f.name);
        out << inner << "[[nodiscard]] std::string_view " << get_view_fn
            << "() const noexcept { return this->" << ro.member_var << " == " << case_val
            << " ? std::string_view(this->" << ident << ") : " << def_view_fn << "(); }\n";
        out << inner << "[[nodiscard]] std::string " << get_fn << "() const { return this->"
            << ro.member_var << " == " << case_val << " ? this->" << ident << " : " << def_fn
            << "(); }\n";
      } else {
        out << inner << "[[nodiscard]] std::string_view " << get_view_fn
            << "() const noexcept { return this->" << ident << "; }\n";
        out << inner << "[[nodiscard]] std::string " << get_fn << "() const { return this->"
            << ident << "; }\n";
      }
    } else if (f.type == FieldType::Bytes) {
      const std::string def_view_fn = default_view_fn_name(f);
      const std::string get_view_fn = safe_join_ident(get_fn, "_view");
      if (is_opt_scalar) {
        out << inner << "[[nodiscard]] std::span<const uint8_t> " << get_view_fn
            << "() const noexcept { return this->" << ident
            << ".has_value() ? std::span<const uint8_t>(*this->" << ident << ") : " << def_view_fn
            << "(); }\n";
        out << inner << "[[nodiscard]] std::vector<uint8_t> " << get_fn
            << "() const { return this->" << ident << ".has_value() ? *this->" << ident << " : "
            << def_fn << "(); }\n";
      } else if (is_oneof) {
        const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
        const std::string case_val = ro.enum_name + "::k" + to_pascal_case(f.name);
        out << inner << "[[nodiscard]] std::span<const uint8_t> " << get_view_fn
            << "() const noexcept { return this->" << ro.member_var << " == " << case_val
            << " ? std::span<const uint8_t>(this->" << ident << ") : " << def_view_fn << "(); }\n";
        out << inner << "[[nodiscard]] std::vector<uint8_t> " << get_fn
            << "() const { return this->" << ro.member_var << " == " << case_val << " ? this->"
            << ident << " : " << def_fn << "(); }\n";
      } else {
        out << inner << "[[nodiscard]] std::span<const uint8_t> " << get_view_fn
            << "() const noexcept { return this->" << ident << "; }\n";
        out << inner << "[[nodiscard]] std::vector<uint8_t> " << get_fn
            << "() const { return this->" << ident << "; }\n";
      }
    } else {
      const std::string cpp_t = scalar_cpp_type(f, catalog);
      if (is_opt_scalar) {
        out << inner << "[[nodiscard]] " << cpp_t << " " << get_fn
            << "() const noexcept { return this->" << ident << ".has_value() ? *this->" << ident
            << " : " << def_fn << "(); }\n";
      } else if (is_oneof) {
        const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
        const std::string case_val = ro.enum_name + "::k" + to_pascal_case(f.name);
        out << inner << "[[nodiscard]] " << cpp_t << " " << get_fn
            << "() const noexcept { return this->" << ro.member_var << " == " << case_val
            << " ? this->" << ident << " : " << def_fn << "(); }\n";
      } else {
        out << inner << "[[nodiscard]] " << cpp_t << " " << get_fn
            << "() const noexcept { return this->" << ident << "; }\n";
      }
    }
  }
  if (emitted_default_section) {
    out << "\n";
  }

  // Real oneof ergonomic helpers
  for (const auto& ro : plan.real_oneofs) {
    out << inner << "[[nodiscard]] " << ro.enum_name << " " << ro.case_fn_name
        << "() const noexcept { return " << ro.member_var << "; }\n";
    out << inner << "void " << ro.clear_fn_name << "();\n";
    for (size_t fi : ro.field_indices) {
      const auto& f = msg.fields[fi];
      const std::string case_val = ro.enum_name + "::k" + to_pascal_case(f.name);
      const std::string fn_suf = sanitize_basic_ident(f.name);
      out << inner << "[[nodiscard]] bool has_" << f.name << "() const noexcept { return "
          << ro.member_var << " == " << case_val << "; }\n";
      if (f.type == FieldType::Message) {
        out << inner << "void set_" << f.name << "(" << resolve_cpp_message(f.type_name, catalog)
            << " v);\n";
      } else {
        out << inner << "void set_" << f.name << "(" << scalar_cpp_type(f, catalog) << " v);\n";
      }
      (void)fn_suf;
    }
    out << "\n";
  }

  out << inner << "bool operator==(const " << rec.struct_ident << "& rhs) const;\n";
  out << inner << "bool operator!=(const " << rec.struct_ident
      << "& rhs) const { return !(*this == rhs); }\n\n";
  out << inner << "void clear();\n\n";
  out << inner
      << "[[nodiscard]] static std::shared_ptr<::omnibuf::SchemaMeta> schema_meta(int schema_depth = 1);\n";
  out << inner
      << "[[nodiscard]] static std::shared_ptr<::omnibuf::SchemaMeta> schema_meta(int schema_depth, std::set<const void*>& active, bool* cyclic = nullptr);\n";
  out << inner
      << "[[nodiscard]] std::shared_ptr<::omnibuf::SchemaMeta> value_schema_meta(int schema_depth = 1) const;\n\n";
  out << inner
      << "[[nodiscard]] size_t min_wire_size(int depth = 0) const noexcept;\n";
  out << inner
      << "[[nodiscard]] size_t max_wire_size_small(int depth = 0) const noexcept;\n";
  out << inner
      << "[[nodiscard]] uint8_t* try_marshal_ptr_fast(uint8_t* p) const noexcept;\n";
  out << inner
      << "[[nodiscard]] const char* try_marshal_omnibuf_fast(::omnibuf::FastWriter& w, int depth = 0, bool check_large = true) const;\n";
  out << inner
      << "[[nodiscard]] const char* try_marshal_omnibuf_submsg_fast(::omnibuf::FastWriter& w, int depth) const;\n";
  out << inner << "void marshal_omnibuf_fast(::omnibuf::FastWriter& w) const;\n";
  out << inner << "void marshal_omnibuf_append(std::vector<uint8_t>& dst) const;\n";
  out << inner
      << "[[nodiscard]] ::omnibuf::Result<std::vector<uint8_t>> try_marshal_omnibuf(::omnibuf::MarshalOptions opts = {}) const;\n";
  out << inner
      << "[[nodiscard]] std::vector<uint8_t> marshal_omnibuf(::omnibuf::MarshalOptions opts = {}) const;\n\n";
  out << inner
      << "[[nodiscard]] ::omnibuf::Result<void> unmarshal_omnibuf(std::span<const uint8_t> data, ::omnibuf::DecodeOptions opts = {});\n";
  out << inner
      << "[[nodiscard]] ::omnibuf::Result<void> decode_omnibuf(std::span<const uint8_t> data, int depth, bool merge, bool is_fresh = false, ::omnibuf::DecodeOptions opts = {});\n";
  out << inner
      << "template <bool ClearUnseen>\n";
  out << inner
      << "[[nodiscard]] const char* decode_omnibuf_impl(std::span<const uint8_t> data, int depth, bool merge, ::omnibuf::DecodeState& state);\n";
  out << inner
      << "[[nodiscard]] const char* decode_omnibuf_raw(std::span<const uint8_t> data, int depth, bool merge, bool is_fresh, ::omnibuf::DecodeState& state);\n";
  out << inner
      << "[[nodiscard]] const char* decode_omnibuf_raw(std::span<const uint8_t> data, int depth, bool merge, bool is_fresh = false);\n";
  out << indent << "};\n\n";

  pending_defined.push_back(full_proto);
  if (indent.empty()) {
    for (const auto& name : pending_defined) {
      defined_messages.insert(name);
    }
    pending_defined.clear();
  }
  ordered_plans.push_back(std::move(plan));
}

void emit_struct_methods(std::ostringstream& out,
                         const MessagePlan& plan,
                         const TypeCatalog& catalog) {
  const MessageRecord& rec = *plan.rec;
  const DescriptorProto& msg = *rec.desc;
  const std::string& qname = rec.cpp_local_path;

  // Oneof helpers
  for (const auto& ro : plan.real_oneofs) {
    out << "inline void " << qname << "::" << ro.clear_fn_name << "() {\n";
    for (size_t fi : ro.field_indices) {
      emit_clear_single_member(out, msg.fields[fi], "this->" + plan.field_idents[fi], false, catalog,
                               "  ");
    }
    out << "  this->" << ro.member_var << " = " << ro.enum_name << "::kNotSet;\n";
    out << "}\n\n";

    for (size_t fi : ro.field_indices) {
      const auto& f = msg.fields[fi];
      const std::string case_val = ro.enum_name + "::k" + to_pascal_case(f.name);
      if (f.type == FieldType::Message) {
        out << "inline void " << qname << "::set_" << f.name << "("
            << resolve_cpp_message(f.type_name, catalog) << " v) {\n";
        out << "  if (this->" << ro.member_var << " != " << case_val << ") this->"
            << ro.clear_fn_name << "();\n";
        out << "  this->" << plan.field_idents[fi] << " = std::move(v);\n";
        out << "  this->" << ro.member_var << " = " << case_val << ";\n";
        out << "}\n\n";
      } else {
        out << "inline void " << qname << "::set_" << f.name << "(" << scalar_cpp_type(f, catalog)
            << " v) {\n";
        out << "  if (this->" << ro.member_var << " != " << case_val << ") this->"
            << ro.clear_fn_name << "();\n";
        out << "  this->" << plan.field_idents[fi] << " = std::move(v);\n";
        out << "  this->" << ro.member_var << " = " << case_val << ";\n";
        out << "}\n\n";
      }
    }
  }

  // operator==
  out << "inline bool " << qname << "::operator==(const " << qname << "& rhs) const {\n";
  out << "  (void)rhs;\n";
  for (size_t i = 0; i < msg.fields.size(); ++i) {
    out << "  if (!(this->" << plan.field_idents[i] << " == rhs." << plan.field_idents[i]
        << ")) return false;\n";
  }
  for (const auto& ro : plan.real_oneofs) {
    out << "  if (this->" << ro.member_var << " != rhs." << ro.member_var << ") return false;\n";
  }
  out << "  return true;\n";
  out << "}\n\n";

  // clear()
  out << "inline void " << qname << "::clear() {\n";
  for (size_t i = 0; i < msg.fields.size(); ++i) {
    const auto& f = msg.fields[i];
    const bool is_opt_scalar = is_explicit_optional_scalar(f, rec.is_proto2);
    emit_clear_single_member(out, f, "this->" + plan.field_idents[i], is_opt_scalar, catalog, "  ");
  }
  for (const auto& ro : plan.real_oneofs) {
    out << "  this->" << ro.member_var << " = " << ro.enum_name << "::kNotSet;\n";
  }
  out << "}\n\n";

  // Cycle-safe schema_meta + value_schema_meta for recursive messages
  out << "inline std::shared_ptr<::omnibuf::SchemaMeta> " << qname
      << "::schema_meta(int schema_depth, std::set<const void*>& active, bool* cyclic) {\n";
  out << "  static const int kTypeToken = 0;\n";
  out << "  if (schema_depth + 1 > ::omnibuf::MAX_CONTAINER_DEPTH) {\n";
  out << "    return nullptr;\n";
  out << "  }\n";
  out << "  if (active.contains(&kTypeToken)) {\n";
  out << "    if (cyclic != nullptr) *cyclic = true;\n";
  out << "    return nullptr;\n";
  out << "  }\n";
  out << "  active.insert(&kTypeToken);\n";
  out << "  auto meta = std::make_shared<::omnibuf::SchemaMeta>();\n";
  out << "  meta->type_name = \"" << msg.name << "\";\n";
  for (const auto& f : msg.fields) {
    out << "  meta->fields[" << f.number << "u] = \"" << f.name << "\";\n";
    if (f.type == FieldType::Message) {
      const std::string target = trim_leading_dot(f.type_name);
      auto map_it = catalog.map_entries.find(target);
      if (map_it != catalog.map_entries.end()) {
        if (map_it->second.val_type == FieldType::Message) {
          out << "  if (schema_depth + 3 <= ::omnibuf::MAX_CONTAINER_DEPTH) {\n";
          out << "    if (auto c = " << resolve_cpp_message(map_it->second.val_type_name, catalog)
              << "::schema_meta(schema_depth + 2, active, cyclic)) meta->children[" << f.number
              << "u] = std::move(c);\n";
          out << "  }\n";
        }
      } else {
        out << "  if (schema_depth + 3 <= ::omnibuf::MAX_CONTAINER_DEPTH) {\n";
        out << "    if (auto c = " << resolve_cpp_message(f.type_name, catalog)
            << "::schema_meta(schema_depth + 2, active, cyclic)) meta->children[" << f.number
            << "u] = std::move(c);\n";
        out << "  }\n";
      }
    }
  }
  out << "  active.erase(&kTypeToken);\n";
  out << "  return meta;\n";
  out << "}\n\n";

  out << "inline std::shared_ptr<::omnibuf::SchemaMeta> " << qname
      << "::schema_meta(int schema_depth) {\n";
  out << "  std::set<const void*> active;\n";
  out << "  return schema_meta(schema_depth, active, nullptr);\n";
  out << "}\n\n";

  out << "inline std::shared_ptr<::omnibuf::SchemaMeta> " << qname
      << "::value_schema_meta(int schema_depth) const {\n";
  out << "  if (schema_depth + 1 > ::omnibuf::MAX_CONTAINER_DEPTH) return nullptr;\n";
  out << "  auto meta = std::make_shared<::omnibuf::SchemaMeta>();\n";
  out << "  meta->type_name = \"" << msg.name << "\";\n";
  for (size_t i = 0; i < msg.fields.size(); ++i) {
    const auto& f = msg.fields[i];
    const std::string ident = "this->" + plan.field_idents[i];
    out << "  meta->fields[" << f.number << "u] = \"" << f.name << "\";\n";
    if (f.type == FieldType::Message) {
      const std::string target = trim_leading_dot(f.type_name);
      auto map_it = catalog.map_entries.find(target);
      out << "  if (schema_depth + 3 <= ::omnibuf::MAX_CONTAINER_DEPTH) {\n";
      if (map_it != catalog.map_entries.end()) {
        if (map_it->second.val_type == FieldType::Message) {
          out << "    std::shared_ptr<::omnibuf::SchemaMeta> child;\n";
          out << "    for (const auto& [_, sv] : " << ident << ") {\n";
          out << "      child = ::omnibuf::merge_schema_meta(child, sv.value_schema_meta(schema_depth + 2));\n";
          out << "    }\n";
          out << "    if (child) meta->children[" << f.number << "u] = std::move(child);\n";
        }
      } else if (f.label == FieldLabel::Repeated) {
        out << "    std::shared_ptr<::omnibuf::SchemaMeta> child;\n";
        out << "    for (const auto& elem : " << ident << ") {\n";
        out << "      child = ::omnibuf::merge_schema_meta(child, elem.value_schema_meta(schema_depth + 2));\n";
        out << "    }\n";
        out << "    if (child) meta->children[" << f.number << "u] = std::move(child);\n";
      } else if (is_real_oneof_field(f)) {
        const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
        const std::string case_val = ro.enum_name + "::k" + to_pascal_case(f.name);
        out << "    if (this->" << ro.member_var << " == " << case_val << " && " << ident
            << ".has_value()) {\n";
        out << "      if (auto c = " << ident
            << "->value_schema_meta(schema_depth + 2)) meta->children[" << f.number
            << "u] = std::move(c);\n";
        out << "    }\n";
      } else {
        out << "    if (" << ident << ".has_value()) {\n";
        out << "      if (auto c = " << ident
            << "->value_schema_meta(schema_depth + 2)) meta->children[" << f.number
            << "u] = std::move(c);\n";
        out << "    }\n";
      }
      out << "  }\n";
    }
  }
  out << "  return meta;\n";
  out << "}\n\n";

  // min_wire_size (strict lower bound for >16 KiB container backpatch heuristic)
  out << "inline size_t " << qname << "::min_wire_size(int depth) const noexcept {\n";
  out << "  if (depth > ::omnibuf::MAX_CONTAINER_DEPTH) return 0u;\n";
  out << "  size_t sz = 0u;\n";
  for (size_t i = 0; i < msg.fields.size(); ++i) {
    const auto& f = msg.fields[i];
    const std::string ident = "this->" + plan.field_idents[i];
    const bool is_repeated = (f.label == FieldLabel::Repeated);
    const bool is_opt_scalar = is_explicit_optional_scalar(f, rec.is_proto2);
    const bool is_oneof = is_real_oneof_field(f);
    std::string guard_open;
    std::string guard_close;
    std::string ind = "  ";
    if (is_oneof) {
      const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
      guard_open = "  if (this->" + ro.member_var + " == " + ro.enum_name + "::k" +
                   to_pascal_case(f.name) + ") {\n";
      guard_close = "  }\n";
      ind = "    ";
    }
    if (f.type == FieldType::Message) {
      const std::string target = trim_leading_dot(f.type_name);
      auto map_it = catalog.map_entries.find(target);
      if (map_it != catalog.map_entries.end()) {
        const auto& mi = map_it->second;
        out << "  sz += 6u;\n";
        if (mi.val_type == FieldType::Message) {
          out << "  for (const auto& [_, sv] : " << ident << ") {\n";
          out << "    sz += 3u + sv.min_wire_size(depth + 2);\n";
          out << "  }\n";
        } else {
          out << "  sz += " << ident << ".size() * 2u;\n";
        }
      } else if (is_repeated) {
        out << "  sz += 5u;\n";
        out << "  for (const auto& elem : " << ident << ") {\n";
        out << "    sz += 2u + elem.min_wire_size(depth + 2);\n";
        out << "  }\n";
      } else {
        out << guard_open;
        out << ind << "if (" << ident << ".has_value()) {\n";
        out << ind << "  sz += 3u + " << ident << "->min_wire_size(depth + 1);\n";
        out << ind << "}\n";
        out << guard_close;
      }
    } else if (is_repeated) {
      size_t elem_min = 1u;
      if (f.type == FieldType::Fixed32 || f.type == FieldType::Sfixed32 ||
          f.type == FieldType::Float) {
        elem_min = 4u;
      } else if (f.type == FieldType::Fixed64 || f.type == FieldType::Sfixed64 ||
                 f.type == FieldType::Double) {
        elem_min = 8u;
      }
      if (f.type == FieldType::String || f.type == FieldType::Bytes) {
        out << "  sz += 5u;\n";
        out << "  for (const auto& elem : " << ident << ") {\n";
        out << "    sz += 1u + elem.size();\n";
        out << "  }\n";
      } else {
        out << "  sz += 5u + " << ident << ".size() * " << elem_min << "u;\n";
      }
    } else if (is_opt_scalar) {
      out << "  if (" << ident << ".has_value()) {\n";
      if (f.type == FieldType::String || f.type == FieldType::Bytes) {
        out << "    sz += 2u + " << ident << "->size();\n";
      } else if (f.type == FieldType::Fixed64 || f.type == FieldType::Sfixed64 ||
                 f.type == FieldType::Double) {
        out << "    sz += 9u;\n";
      } else if (f.type == FieldType::Fixed32 || f.type == FieldType::Sfixed32 ||
                 f.type == FieldType::Float) {
        out << "    sz += 5u;\n";
      } else if (f.type == FieldType::Bool) {
        out << "    sz += 1u;\n";
      } else {
        out << "    sz += 2u;\n";
      }
      out << "  }\n";
    } else {
      out << guard_open;
      if (f.type == FieldType::String || f.type == FieldType::Bytes) {
        out << ind << "sz += 2u + " << ident << ".size();\n";
      } else if (f.type == FieldType::Fixed64 || f.type == FieldType::Sfixed64 ||
                 f.type == FieldType::Double) {
        out << ind << "sz += 9u;\n";
      } else if (f.type == FieldType::Fixed32 || f.type == FieldType::Sfixed32 ||
                 f.type == FieldType::Float) {
        out << ind << "sz += 5u;\n";
      } else if (f.type == FieldType::Bool) {
        out << ind << "sz += 1u;\n";
      } else {
        out << ind << "sz += 2u;\n";
      }
      out << guard_close;
    }
  }
  out << "  return sz;\n";
  out << "}\n\n";

  // try_marshal_omnibuf_fast, try_marshal_omnibuf_submsg_fast & marshal wrappers
  const bool is_leaf = is_flat_leaf_message(msg, plan);
  size_t leaf_fixed_max = 0;
  std::vector<std::string> leaf_var_size_exprs;
  if (is_leaf) {
    for (size_t i = 0; i < msg.fields.size(); ++i) {
      const auto& f = msg.fields[i];
      leaf_fixed_max += field_max_fixed_wire_bytes(f);
      if (f.type == FieldType::String || f.type == FieldType::Bytes) {
        const bool is_opt = is_explicit_optional_scalar(f, rec.is_proto2);
        if (is_opt) {
          leaf_var_size_exprs.push_back("(this->" + plan.field_idents[i] + ".has_value() ? this->" +
                                        plan.field_idents[i] + "->size() : 0u)");
        } else {
          leaf_var_size_exprs.push_back("this->" + plan.field_idents[i] + ".size()");
        }
      }
    }
  }

  out << "inline const char* " << qname
      << "::try_marshal_omnibuf_fast(::omnibuf::FastWriter& w, int depth, bool check_large) const {\n";
  out << "  (void)w;\n";
  out << "  (void)check_large;\n";
  out << "  if (depth > ::omnibuf::MAX_CONTAINER_DEPTH) [[unlikely]] {\n";
  out << "    return \"omnibuf: max nesting depth exceeded\";\n";
  out << "  }\n";
  if (is_leaf) {
    out << "  size_t max_bytes = " << leaf_fixed_max << "u;\n";
    for (const auto& expr : leaf_var_size_exprs) {
      out << "  max_bytes += " << expr << ";\n";
    }
    out << "  if (max_bytes <= 512u) [[likely]] {\n";
    out << "    w.ensure(max_bytes);\n";
    out << "    uint8_t* p = w.raw_cur();\n";
    emit_flat_leaf_ptr_range(out, msg, plan, rec.is_proto2, 0, msg.fields.size(), "p", "    ");
    out << "    w.set_raw_cur(p);\n";
    out << "    return nullptr;\n";
    out << "  }\n";
  }
  for (size_t i = 0; i < msg.fields.size();) {
    // Coalesce contiguous runs of >= 2 non-oneof, non-repeated, non-message scalar fields
    // into a single w.ensure(...) + raw-pointer write block when bounded <= 512 bytes.
    auto is_run_scalar = [&](size_t idx) -> bool {
      const auto& rf = msg.fields[idx];
      return rf.label != FieldLabel::Repeated && rf.type != FieldType::Message &&
             rf.type != FieldType::Group && !is_real_oneof_field(rf);
    };
    if (!is_leaf && is_run_scalar(i)) {
      size_t j = i;
      size_t run_fixed_max = 0;
      std::vector<std::string> run_var_exprs;
      while (j < msg.fields.size() && is_run_scalar(j)) {
        const auto& rf = msg.fields[j];
        run_fixed_max += field_max_fixed_wire_bytes(rf);
        if (rf.type == FieldType::String || rf.type == FieldType::Bytes) {
          const bool is_opt = is_explicit_optional_scalar(rf, rec.is_proto2);
          if (is_opt) {
            run_var_exprs.push_back("(this->" + plan.field_idents[j] + ".has_value() ? this->" +
                                    plan.field_idents[j] + "->size() : 0u)");
          } else {
            run_var_exprs.push_back("this->" + plan.field_idents[j] + ".size()");
          }
        }
        ++j;
      }
      if (j - i >= 2) {
        out << "  {\n";
        out << "    size_t run_max = " << run_fixed_max << "u;\n";
        for (const auto& expr : run_var_exprs) {
          out << "    run_max += " << expr << ";\n";
        }
        out << "    if (run_max <= 512u) [[likely]] {\n";
        out << "      w.ensure(run_max);\n";
        out << "      uint8_t* p = w.raw_cur();\n";
        emit_flat_leaf_ptr_range(out, msg, plan, rec.is_proto2, i, j, "p", "      ");
        out << "      w.set_raw_cur(p);\n";
        out << "    } else {\n";
        for (size_t k = i; k < j; ++k) {
          const auto& fk = msg.fields[k];
          const bool is_opt_k = is_explicit_optional_scalar(fk, rec.is_proto2);
          emit_try_encode_field_fast(out, fk, "this->" + plan.field_idents[k], is_opt_k, "",
                                     catalog, "w", "depth", "check_large", "      ");
        }
        out << "    }\n";
        out << "  }\n";
        i = j;
        continue;
      }
    }
    const auto& f = msg.fields[i];
    const bool is_opt_scalar = is_explicit_optional_scalar(f, rec.is_proto2);
    std::string oneof_guard;
    if (is_real_oneof_field(f)) {
      const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
      oneof_guard = "this->" + ro.member_var + " == " + ro.enum_name + "::k" +
                    to_pascal_case(f.name);
    }
    emit_try_encode_field_fast(out, f, "this->" + plan.field_idents[i], is_opt_scalar, oneof_guard,
                               catalog, "w", "depth", "check_large", "  ");
    ++i;
  }
  out << "  return nullptr;\n";
  out << "}\n\n";

  out << "inline const char* " << qname
      << "::try_marshal_omnibuf_submsg_fast(::omnibuf::FastWriter& w, int depth) const {\n";
  if (is_leaf) {
    out << "  if (depth > ::omnibuf::MAX_CONTAINER_DEPTH) [[unlikely]] {\n";
    out << "    return \"omnibuf: max nesting depth exceeded\";\n";
    out << "  }\n";
    out << "  size_t max_bytes = " << leaf_fixed_max << "u;\n";
    for (const auto& expr : leaf_var_size_exprs) {
      out << "  max_bytes += " << expr << ";\n";
    }
    out << "  if (max_bytes <= 512u) [[likely]] {\n";
    out << "    w.ensure(2u + max_bytes);\n";
    out << "    uint8_t* const start = w.raw_cur();\n";
    out << "    uint8_t* p = start + 2;\n";
    emit_flat_leaf_ptr_range(out, msg, plan, rec.is_proto2, 0, msg.fields.size(), "p", "    ");
    out << "    const size_t body_len = static_cast<size_t>(p - (start + 2));\n";
    out << "    ::omnibuf::write_u16_le(start, static_cast<uint16_t>((body_len << 2) | 2u));\n";
    out << "    w.set_raw_cur(p);\n";
    out << "    return nullptr;\n";
    out << "  }\n";
  }
  out << "  const size_t len_pos = w.reserve_len_2b();\n";
  out << "  if (const char* err = try_marshal_omnibuf_fast(w, depth, false)) [[unlikely]] return err;\n";
  out << "  w.backpatch_len(len_pos);\n";
  out << "  return nullptr;\n";
  out << "}\n\n";

  out << "inline void " << qname << "::marshal_omnibuf_fast(::omnibuf::FastWriter& w) const {\n";
  out << "  if (const char* err = try_marshal_omnibuf_fast(w)) [[unlikely]] {\n";
  out << "    throw std::invalid_argument(err);\n";
  out << "  }\n";
  out << "}\n\n";

  // Small-message upper bound + single-pointer raw encoder (<= 1024B): avoids FastWriter,
  // per-field ensure() checks, double string-array loops, and container backpatch indirection.
  bool supports_ptr_fast = plan.real_oneofs.empty();
  if (supports_ptr_fast) {
    for (size_t i = 0; i < msg.fields.size(); ++i) {
      const auto& f = msg.fields[i];
      if (f.type == FieldType::Message) {
        if (catalog.map_entries.contains(trim_leading_dot(f.type_name)) || plan.field_uses_box[i]) {
          supports_ptr_fast = false;
          break;
        }
      }
    }
  }

  out << "inline size_t " << qname << "::max_wire_size_small(int depth) const noexcept {\n";
  if (!supports_ptr_fast) {
    out << "  (void)depth;\n";
    out << "  return 2048u;\n";
  } else {
    out << "  if (depth + 2 > ::omnibuf::MAX_CONTAINER_DEPTH) [[unlikely]] return 2048u;\n";
    size_t const_fixed = 0;
    for (size_t i = 0; i < msg.fields.size(); ++i) {
      const auto& f = msg.fields[i];
      if (f.label != FieldLabel::Repeated && f.type != FieldType::Message) {
        const_fixed += field_max_fixed_wire_bytes(f);
      }
    }
    out << "  size_t sz = " << const_fixed << "u;\n";
    for (size_t i = 0; i < msg.fields.size(); ++i) {
      const auto& f = msg.fields[i];
      const std::string ident = "this->" + plan.field_idents[i];
      const bool is_repeated = (f.label == FieldLabel::Repeated);
      const bool is_opt_scalar = is_explicit_optional_scalar(f, rec.is_proto2);
      const uint64_t fnum = f.number;
      if (f.type == FieldType::Message) {
        const size_t tag_sz = omnibuf::varint_size((fnum << 4) | omnibuf::WireSubMsg);
        if (is_repeated) {
          const size_t arr_tag_sz = omnibuf::varint_size((fnum << 4) | omnibuf::WireArray);
          out << "  if (" << ident << ".size() > 64u) [[unlikely]] return 2048u;\n";
          out << "  sz += " << (arr_tag_sz + 5u) << "u;\n";
          out << "  for (const auto& elem : " << ident << ") {\n";
          out << "    const size_t es = elem.max_wire_size_small(depth + 2);\n";
          out << "    if (es > 1024u) [[unlikely]] return 2048u;\n";
          out << "    sz += 2u + es;\n";
          out << "  }\n";
        } else {
          out << "  if (" << ident << ".has_value()) {\n";
          out << "    const size_t ss = " << ident << "->max_wire_size_small(depth + 1);\n";
          out << "    if (ss > 1024u) [[unlikely]] return 2048u;\n";
          out << "    sz += " << (tag_sz + 2u) << "u + ss;\n";
          out << "  }\n";
        }
      } else if (is_repeated) {
        const size_t arr_tag_sz = omnibuf::varint_size((fnum << 4) | omnibuf::WireArray);
        out << "  if (" << ident << ".size() > 64u) [[unlikely]] return 2048u;\n";
        if (f.type == FieldType::String || f.type == FieldType::Bytes) {
          out << "  sz += " << (arr_tag_sz + 5u) << "u;\n";
          out << "  for (const auto& elem : " << ident << ") {\n";
          out << "    if (elem.size() > 1024u) [[unlikely]] return 2048u;\n";
          out << "    sz += 2u + elem.size();\n";
          out << "  }\n";
        } else {
          size_t elem_max = 9u;
          if (f.type == FieldType::Bool) elem_max = 1u;
          else if (f.type == FieldType::Fixed32 || f.type == FieldType::Sfixed32 ||
                   f.type == FieldType::Float) elem_max = 4u;
          else if (f.type == FieldType::Fixed64 || f.type == FieldType::Sfixed64 ||
                   f.type == FieldType::Double) elem_max = 8u;
          out << "  sz += " << (arr_tag_sz + 5u) << "u + " << ident << ".size() * " << elem_max
              << "u;\n";
        }
      } else if (f.type == FieldType::String || f.type == FieldType::Bytes) {
        if (is_opt_scalar) {
          out << "  if (" << ident << ".has_value()) {\n";
          out << "    if (" << ident << "->size() > 1024u) [[unlikely]] return 2048u;\n";
          out << "    sz += " << ident << "->size();\n";
          out << "  }\n";
        } else {
          out << "  if (" << ident << ".size() > 1024u) [[unlikely]] return 2048u;\n";
          out << "  sz += " << ident << ".size();\n";
        }
      }
    }
    out << "  return sz;\n";
  }
  out << "}\n\n";

  out << (is_leaf ? "OMNIBUF_ALWAYS_INLINE inline uint8_t* " : "inline uint8_t* ") << qname
      << "::try_marshal_ptr_fast(uint8_t* OMNIBUF_RESTRICT p) const noexcept {\n";
  if (supports_ptr_fast) {
    for (size_t i = 0; i < msg.fields.size(); ++i) {
      const auto& f = msg.fields[i];
      const std::string ident = "this->" + plan.field_idents[i];
      const uint64_t fnum = f.number;
      const bool is_repeated = (f.label == FieldLabel::Repeated);
      const bool is_opt = is_explicit_optional_scalar(f, rec.is_proto2);
      if (f.type == FieldType::Message) {
        if (is_repeated) {
          const uint64_t arr_tag = (fnum << 4) | omnibuf::WireArray;
          out << "  {\n";
          out << "    p = ::omnibuf::write_const_varint_raw<" << arr_tag << "ULL>(p);\n";
          out << "    uint8_t* const arr_start = p;\n";
          out << "    p += 2;\n";
          out << "    *p++ = ::omnibuf::WireSubMsg;\n";
          out << "    p = ::omnibuf::write_varint_raw(p, " << ident << ".size());\n";
          out << "    for (const auto& elem : " << ident << ") {\n";
          out << "      uint8_t* const elem_start = p;\n";
          out << "      p = elem.try_marshal_ptr_fast(p + 2);\n";
          out << "      if (p == nullptr) [[unlikely]] return nullptr;\n";
          out << "      const size_t elen = static_cast<size_t>(p - (elem_start + 2));\n";
          out << "      ::omnibuf::write_u16_le(elem_start, static_cast<uint16_t>((elen << 2) | 2u));\n";
          out << "    }\n";
          out << "    const size_t alen = static_cast<size_t>(p - (arr_start + 2));\n";
          out << "    ::omnibuf::write_u16_le(arr_start, static_cast<uint16_t>((alen << 2) | 2u));\n";
          out << "  }\n";
        } else {
          const uint64_t sub_tag = (fnum << 4) | omnibuf::WireSubMsg;
          out << "  if (" << ident << ".has_value()) {\n";
          out << "    p = ::omnibuf::write_const_varint_raw<" << sub_tag << "ULL>(p);\n";
          out << "    uint8_t* const sub_start = p;\n";
          out << "    p = " << ident << "->try_marshal_ptr_fast(p + 2);\n";
          out << "    if (p == nullptr) [[unlikely]] return nullptr;\n";
          out << "    const size_t slen = static_cast<size_t>(p - (sub_start + 2));\n";
          out << "    ::omnibuf::write_u16_le(sub_start, static_cast<uint16_t>((slen << 2) | 2u));\n";
          out << "  }\n";
        }
        continue;
      }
      if (is_repeated) {
        const uint64_t arr_tag = (fnum << 4) | omnibuf::WireArray;
        const uint8_t elem_wt = scalar_wire_const(f.type);
        out << "  {\n";
        out << "    p = ::omnibuf::write_const_varint_raw<" << arr_tag << "ULL>(p);\n";
        out << "    uint8_t* const arr_start = p;\n";
        out << "    p += 2;\n";
        out << "    *p++ = " << static_cast<unsigned>(elem_wt) << "u;\n";
        out << "    p = ::omnibuf::write_varint_raw(p, " << ident << ".size());\n";
        switch (f.type) {
          case FieldType::String:
            out << "    for (const auto& s : " << ident << ") {\n";
            out << "      p = ::omnibuf::write_utf8_len_bytes_raw(p, s.data(), s.size());\n";
            out << "      if (p == nullptr) [[unlikely]] return nullptr;\n";
            out << "    }\n";
            break;
          case FieldType::Bytes:
            out << "    for (const auto& b : " << ident << ") {\n";
            out << "      const uint8_t* const bdata = b.data();\n";
            out << "      const size_t blen = b.size();\n";
            out << "      p = ::omnibuf::write_varint_raw(p, blen);\n";
            out << "      if (blen > 0) { std::memcpy(p, bdata, blen); p += blen; }\n";
            out << "    }\n";
            break;
          case FieldType::Bool:
            out << "    for (bool v : " << ident << ") *p++ = v ? uint8_t{1} : uint8_t{0};\n";
            break;
          case FieldType::Uint32:
          case FieldType::Uint64:
            out << "    for (const auto v : " << ident << ") p = ::omnibuf::write_varint_raw(p, static_cast<uint64_t>(v));\n";
            break;
          case FieldType::Int32:
          case FieldType::Sint32:
          case FieldType::Int64:
          case FieldType::Sint64:
            out << "    for (const auto v : " << ident << ") p = ::omnibuf::write_varint_raw(p, ::omnibuf::encode_zigzag(static_cast<int64_t>(v)));\n";
            break;
          case FieldType::Enum:
            out << "    for (const auto v : " << ident << ") p = ::omnibuf::write_varint_raw(p, ::omnibuf::encode_zigzag(static_cast<int64_t>(static_cast<int32_t>(v))));\n";
            break;
          case FieldType::Fixed32:
          case FieldType::Sfixed32:
          case FieldType::Float:
            out << "    if constexpr (std::endian::native == std::endian::little) {\n";
            out << "      if (!" << ident << ".empty()) { std::memcpy(p, " << ident << ".data(), "
                << ident << ".size() * 4); p += " << ident << ".size() * 4; }\n";
            out << "    } else {\n";
            out << "      for (const auto v : " << ident << ") {\n";
            if (f.type == FieldType::Float) {
              out << "        ::omnibuf::write_u32_le(p, ::omnibuf::float32_to_bits(v)); p += 4;\n";
            } else {
              out << "        ::omnibuf::write_u32_le(p, static_cast<uint32_t>(v)); p += 4;\n";
            }
            out << "      }\n";
            out << "    }\n";
            break;
          case FieldType::Fixed64:
          case FieldType::Sfixed64:
          case FieldType::Double:
            out << "    if constexpr (std::endian::native == std::endian::little) {\n";
            out << "      if (!" << ident << ".empty()) { std::memcpy(p, " << ident << ".data(), "
                << ident << ".size() * 8); p += " << ident << ".size() * 8; }\n";
            out << "    } else {\n";
            out << "      for (const auto v : " << ident << ") {\n";
            if (f.type == FieldType::Double) {
              out << "        ::omnibuf::write_u64_le(p, ::omnibuf::float64_to_bits(v)); p += 8;\n";
            } else {
              out << "        ::omnibuf::write_u64_le(p, static_cast<uint64_t>(v)); p += 8;\n";
            }
            out << "      }\n";
            out << "    }\n";
            break;
          default:
            break;
        }
        out << "    const size_t alen = static_cast<size_t>(p - (arr_start + 2));\n";
        out << "    ::omnibuf::write_u16_le(arr_start, static_cast<uint16_t>((alen << 2) | 2u));\n";
        out << "  }\n";
        continue;
      }
      const std::string val_expr = is_opt ? ("(*" + ident + ")") : ident;
      const std::string ind = is_opt ? "    " : "  ";
      if (is_opt) out << "  if (" << ident << ".has_value()) {\n";
      switch (f.type) {
        case FieldType::Uint32:
        case FieldType::Uint64: {
          const uint64_t tag = (fnum << 4) | omnibuf::WireUint;
          out << ind << "p = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(p);\n";
          out << ind << "p = ::omnibuf::write_varint_raw(p, static_cast<uint64_t>(" << val_expr
              << "));\n";
          break;
        }
        case FieldType::Int32:
        case FieldType::Sint32:
        case FieldType::Int64:
        case FieldType::Sint64: {
          const uint64_t tag = (fnum << 4) | omnibuf::WireSint;
          out << ind << "p = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(p);\n";
          out << ind << "p = ::omnibuf::write_varint_raw(p, ::omnibuf::encode_zigzag(static_cast<int64_t>("
              << val_expr << ")));\n";
          break;
        }
        case FieldType::Enum: {
          const uint64_t tag = (fnum << 4) | omnibuf::WireSint;
          out << ind << "p = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(p);\n";
          out << ind << "p = ::omnibuf::write_varint_raw(p, ::omnibuf::encode_zigzag(static_cast<int64_t>(static_cast<int32_t>("
              << val_expr << "))));\n";
          break;
        }
        case FieldType::Bool: {
          const uint64_t tag_false = (fnum << 4) | omnibuf::WireBoolFalse;
          const uint64_t tag_true = (fnum << 4) | omnibuf::WireBoolTrue;
          if (omnibuf::varint_size(tag_true) == 1) {
            out << ind << "*p++ = static_cast<uint8_t>(((" << val_expr << " ? " << tag_true
                << "u : " << tag_false << "u) << 1) | 1u);\n";
          } else {
            out << ind << "p = " << val_expr << " ? ::omnibuf::write_const_varint_raw<" << tag_true
                << "ULL>(p) : ::omnibuf::write_const_varint_raw<" << tag_false << "ULL>(p);\n";
          }
          break;
        }
        case FieldType::Fixed32:
        case FieldType::Sfixed32:
        case FieldType::Float: {
          const uint64_t tag = (fnum << 4) | scalar_wire_const(f.type);
          out << ind << "p = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(p);\n";
          if (f.type == FieldType::Float) {
            out << ind << "::omnibuf::write_u32_le(p, ::omnibuf::float32_to_bits(" << val_expr
                << "));\n";
          } else {
            out << ind << "::omnibuf::write_u32_le(p, static_cast<uint32_t>(" << val_expr << "));\n";
          }
          out << ind << "p += 4;\n";
          break;
        }
        case FieldType::Fixed64:
        case FieldType::Sfixed64:
        case FieldType::Double: {
          const uint64_t tag = (fnum << 4) | scalar_wire_const(f.type);
          out << ind << "p = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(p);\n";
          if (f.type == FieldType::Double) {
            out << ind << "::omnibuf::write_u64_le(p, ::omnibuf::float64_to_bits(" << val_expr
                << "));\n";
          } else {
            out << ind << "::omnibuf::write_u64_le(p, static_cast<uint64_t>(" << val_expr << "));\n";
          }
          out << ind << "p += 8;\n";
          break;
        }
        case FieldType::String: {
          const uint64_t tag = (fnum << 4) | omnibuf::WireString;
          out << ind << "p = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(p);\n";
          out << ind << "p = ::omnibuf::write_utf8_len_bytes_raw(p, (" << val_expr << ").data(), ("
              << val_expr << ").size());\n";
          out << ind << "if (p == nullptr) [[unlikely]] return nullptr;\n";
          break;
        }
        case FieldType::Bytes: {
          const uint64_t tag = (fnum << 4) | omnibuf::WireBytes;
          out << ind << "{\n";
          out << ind << "  const uint8_t* const bdata = (" << val_expr << ").data();\n";
          out << ind << "  const size_t blen = (" << val_expr << ").size();\n";
          out << ind << "  p = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(p);\n";
          out << ind << "  p = ::omnibuf::write_varint_raw(p, blen);\n";
          out << ind << "  if (blen > 0) { std::memcpy(p, bdata, blen); p += blen; }\n";
          out << ind << "}\n";
          break;
        }
        default:
          break;
      }
      if (is_opt) out << "  }\n";
    }
  }
  out << "  return p;\n";
  out << "}\n\n";

  out << "inline void " << qname << "::marshal_omnibuf_append(std::vector<uint8_t>& dst) const {\n";
  if (supports_ptr_fast) {
    out << "  if (max_wire_size_small(0) <= 1024u) [[likely]] {\n";
    out << "    uint8_t buf[1024];\n";
    out << "    uint8_t* p = try_marshal_ptr_fast(buf);\n";
    out << "    if (p == nullptr) [[unlikely]] {\n";
    out << "      throw std::invalid_argument(\"omnibuf: invalid UTF-8 in WireString\");\n";
    out << "    }\n";
    out << "    dst.insert(dst.end(), buf, p);\n";
    out << "    return;\n";
    out << "  }\n";
  }
  out << "  const size_t root_hint = min_wire_size(0);\n";
  out << "  if (root_hint <= 14000u) [[likely]] {\n";
  out << "    ::omnibuf::FastWriter w(dst, 0u);\n";
  out << "    if (const char* err = try_marshal_omnibuf_fast(w, 0, false)) [[unlikely]] {\n";
  out << "      throw std::invalid_argument(err);\n";
  out << "    }\n";
  out << "    w.finish();\n";
  out << "    return;\n";
  out << "  }\n";
  out << "  const size_t pad = (root_hint <= SIZE_MAX - 512u) ? (root_hint + 512u) : root_hint;\n";
  out << "  ::omnibuf::FastWriter w(dst, pad);\n";
  out << "  if (const char* err = try_marshal_omnibuf_fast(w, 0, true)) [[unlikely]] {\n";
  out << "    throw std::invalid_argument(err);\n";
  out << "  }\n";
  out << "  w.finish();\n";
  out << "}\n\n";

  out << "inline ::omnibuf::Result<std::vector<uint8_t>> " << qname
      << "::try_marshal_omnibuf(::omnibuf::MarshalOptions opts) const {\n";
  out << "  std::vector<uint8_t> dst;\n";
  out << "  if (opts.self_describing) {\n";
  out << "    dst.reserve(512);\n";
  out << "    std::set<const void*> active;\n";
  out << "    bool cyclic = false;\n";
  out << "    auto meta = schema_meta(1, active, &cyclic);\n";
  out << "    if (cyclic) {\n";
  out << "      meta = value_schema_meta(1);\n";
  out << "    }\n";
  out << "    if (meta) {\n";
  out << "      auto f0_res = ::omnibuf::try_append_field0_schema_meta(dst, *meta);\n";
  out << "      if (!f0_res) return ::omnibuf::Error{f0_res.error()};\n";
  out << "    }\n";
  out << "  }\n";
  out << "  const size_t root_hint = min_wire_size(0);\n";
  out << "  if (root_hint <= 14000u) [[likely]] {\n";
  out << "    ::omnibuf::FastWriter w(dst, 0u);\n";
  out << "    if (const char* err = try_marshal_omnibuf_fast(w, 0, false)) [[unlikely]] {\n";
  out << "      return ::omnibuf::Error{err};\n";
  out << "    }\n";
  out << "    w.finish();\n";
  out << "    return dst;\n";
  out << "  }\n";
  out << "  const size_t pad = (root_hint <= SIZE_MAX - 512u) ? (root_hint + 512u) : root_hint;\n";
  out << "  ::omnibuf::FastWriter w(dst, pad);\n";
  out << "  if (const char* err = try_marshal_omnibuf_fast(w, 0, true)) [[unlikely]] {\n";
  out << "    return ::omnibuf::Error{err};\n";
  out << "  }\n";
  out << "  w.finish();\n";
  out << "  return dst;\n";
  out << "}\n\n";

  out << "inline std::vector<uint8_t> " << qname
      << "::marshal_omnibuf(::omnibuf::MarshalOptions opts) const {\n";
  out << "  std::vector<uint8_t> dst;\n";
  out << "  if (opts.self_describing) [[unlikely]] {\n";
  out << "    dst.reserve(512);\n";
  out << "    std::set<const void*> active;\n";
  out << "    bool cyclic = false;\n";
  out << "    auto meta = schema_meta(1, active, &cyclic);\n";
  out << "    if (cyclic) {\n";
  out << "      meta = value_schema_meta(1);\n";
  out << "    }\n";
  out << "    if (meta) {\n";
  out << "      ::omnibuf::append_field0_schema_meta(dst, *meta);\n";
  out << "    }\n";
  out << "  }\n";
  out << "  const size_t root_hint = min_wire_size(0);\n";
  out << "  if (root_hint <= 14000u) [[likely]] {\n";
  out << "    ::omnibuf::FastWriter w(dst, 0u);\n";
  out << "    if (const char* err = try_marshal_omnibuf_fast(w, 0, false)) [[unlikely]] {\n";
  out << "      throw std::invalid_argument(err);\n";
  out << "    }\n";
  out << "    w.finish();\n";
  out << "    return dst;\n";
  out << "  }\n";
  out << "  const size_t pad = (root_hint <= SIZE_MAX - 512u) ? (root_hint + 512u) : root_hint;\n";
  out << "  ::omnibuf::FastWriter w(dst, pad);\n";
  out << "  if (const char* err = try_marshal_omnibuf_fast(w, 0, true)) [[unlikely]] {\n";
  out << "    throw std::invalid_argument(err);\n";
  out << "  }\n";
  out << "  w.finish();\n";
  out << "  return dst;\n";
  out << "}\n\n";

  // unmarshal_omnibuf & decode_omnibuf
  out << "inline ::omnibuf::Result<void> " << qname
      << "::unmarshal_omnibuf(std::span<const uint8_t> data, ::omnibuf::DecodeOptions opts) {\n";
  out << "  if (data.size() > opts.max_message_bytes) [[unlikely]] {\n";
  out << "    return ::omnibuf::Error{\"omnibuf: message exceeds max_message_bytes\"};\n";
  out << "  }\n";
  out << "  ::omnibuf::DecodeState state{opts, 0};\n";
  out << "  const char* err = decode_omnibuf_raw(data, 0, false, false, state);\n";
  out << "  if (err != nullptr) [[unlikely]] return ::omnibuf::Error{err};\n";
  out << "  return ::omnibuf::Result<void>::success();\n";
  out << "}\n\n";

  out << "inline ::omnibuf::Result<void> " << qname
      << "::decode_omnibuf(std::span<const uint8_t> data, int depth, bool merge, bool is_fresh, ::omnibuf::DecodeOptions opts) {\n";
  out << "  if (data.size() > opts.max_message_bytes) [[unlikely]] {\n";
  out << "    return ::omnibuf::Error{\"omnibuf: message exceeds max_message_bytes\"};\n";
  out << "  }\n";
  out << "  ::omnibuf::DecodeState state{opts, 0};\n";
  out << "  const char* err = decode_omnibuf_raw(data, depth, merge, is_fresh, state);\n";
  out << "  if (err != nullptr) [[unlikely]] return ::omnibuf::Error{err};\n";
  out << "  return ::omnibuf::Result<void>::success();\n";
  out << "}\n\n";

  out << "inline const char* " << qname
      << "::decode_omnibuf_raw(std::span<const uint8_t> data, int depth, bool merge, bool is_fresh) {\n";
  out << "  ::omnibuf::DecodeState state{};\n";
  out << "  return decode_omnibuf_raw(data, depth, merge, is_fresh, state);\n";
  out << "}\n\n";

  const size_t seen_words = std::max<size_t>(1, (msg.fields.size() + 63) / 64);

  out << "inline const char* " << qname
      << "::decode_omnibuf_raw(std::span<const uint8_t> data, int depth, bool merge, bool is_fresh, ::omnibuf::DecodeState& state) {\n";
  out << "  if (!merge && !is_fresh) {\n";
  out << "    return decode_omnibuf_impl<true>(data, depth, merge, state);\n";
  out << "  }\n";
  out << "  return decode_omnibuf_impl<false>(data, depth, merge, state);\n";
  out << "}\n\n";

  out << "template <bool ClearUnseen>\n";
  out << "inline const char* " << qname
      << "::decode_omnibuf_impl(std::span<const uint8_t> data, int depth, bool merge, ::omnibuf::DecodeState& state) {\n";
  out << "  if (depth > state.opts.max_depth) [[unlikely]] {\n";
  out << "    return \"omnibuf: max nesting depth exceeded\";\n";
  out << "  }\n";
  out << "  (void)merge;\n";
  out << "  std::array<uint64_t, " << seen_words << "> seen_words{};\n";
  out << "  (void)seen_words;\n";
  out << "  const size_t n = data.size();\n";
  out << "  const uint8_t* base = data.data();\n";
  out << "  size_t pos = 0;\n";
  out << "  while (pos < n) {\n";
  out << "    uint64_t tag = 0;\n";
  out << "    const uint8_t b0 = base[pos];\n";
  out << "    if ((b0 & 1u) != 0) [[likely]] {\n";
  out << "      tag = static_cast<uint64_t>(b0 >> 1);\n";
  out << "      ++pos;\n";
  out << "    } else if ((b0 & 2u) != 0 && pos + 2 <= n) {\n";
  out << "      tag = static_cast<uint64_t>(::omnibuf::read_u16_le(base + pos) >> 2);\n";
  out << "      pos += 2;\n";
  out << "    } else {\n";
  out << "      const auto [t64, tn] = ::omnibuf::decode_varint(data.subspan(pos));\n";
  out << "      if (tn == 0 || (t64 >> 4) > ::omnibuf::MAX_FIELD_NUMBER) [[unlikely]] {\n";
  out << "        return \"omnibuf: invalid tag\";\n";
  out << "      }\n";
  out << "      tag = t64;\n";
  out << "      pos += tn;\n";
  out << "    }\n";
  out << "    switch (tag) {\n";
  out << "      case ::omnibuf::WireSubMsg: {\n";
  out << "        auto f0 = ::omnibuf::validate_field0(data, pos, ::omnibuf::WireSubMsg, depth, state);\n";
  out << "        if (!f0) return \"omnibuf: invalid Field #0\";\n";
  out << "        pos = f0.value();\n";
  out << "        break;\n";
  out << "      }\n";

  auto emit_oneof_activate = [&](size_t field_idx, std::string_view ind) {
    const auto& f = msg.fields[field_idx];
    if (!is_real_oneof_field(f)) return;
    const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
    const std::string case_val = ro.enum_name + "::k" + to_pascal_case(f.name);
    out << ind << "if (this->" << ro.member_var << " != " << case_val << ") {\n";
    for (size_t sib_fi : ro.field_indices) {
      if (sib_fi == field_idx) continue;
      emit_clear_single_member(out, msg.fields[sib_fi], "this->" + plan.field_idents[sib_fi], false,
                               catalog, std::string(ind) + "  ");
      const size_t sw = sib_fi >> 6;
      const uint64_t sb = uint64_t{1} << (sib_fi & 63u);
      out << ind << "  seen_words[" << sw << "] &= ~" << sb << "ULL;\n";
    }
    out << ind << "  this->" << ro.member_var << " = " << case_val << ";\n";
    out << ind << "}\n";
  };

  for (size_t idx = 0; idx < msg.fields.size(); ++idx) {
    const auto& f = msg.fields[idx];
    const std::string ident = "this->" + plan.field_idents[idx];
    const uint64_t fnum = f.number;
    const bool is_repeated = (f.label == FieldLabel::Repeated);
    const size_t word_idx = idx >> 6;
    const uint64_t bit_mask = uint64_t{1} << (idx & 63u);

    if (f.type == FieldType::Message) {
      const std::string target = trim_leading_dot(f.type_name);
      auto map_it = catalog.map_entries.find(target);
      if (map_it != catalog.map_entries.end()) {
        const auto& mi = map_it->second;
        const uint64_t case_tag = (fnum << 4) | omnibuf::WireMap;
        out << "      case " << case_tag << "ULL: {\n";
        out << "        if (depth + 1 > state.opts.max_depth) [[unlikely]] {\n";
        out << "          return \"omnibuf: max nesting depth exceeded\";\n";
        out << "        }\n";
        out << "        const auto mr = ::omnibuf::read_len_slice_fast(data, pos, 3);\n";
        out << "        if (!mr) [[unlikely]] return mr.err;\n";
        out << "        if constexpr (ClearUnseen) {\n";
        out << "          if ((seen_words[" << word_idx << "] & " << bit_mask << "ULL) == 0) {\n";
        out << "            " << ident << ".clear();\n";
        out << "          }\n";
        out << "          seen_words[" << word_idx << "] |= " << bit_mask << "ULL;\n";
        out << "        }\n";
        if (mi.val_type == FieldType::Message) {
          out << "        if (!::omnibuf::decode_submsg_map_body<" << wire_const_expr(mi.key_type)
              << ">(" << ident << ", mr.span(), [&](std::span<const uint8_t> sb, auto& sv) {\n";
          out << "          return sv.template decode_omnibuf_impl<false>(sb, depth + 2, false, state) == nullptr;\n";
          out << "        }, &state)) [[unlikely]] {\n";
          out << "          return \"omnibuf: invalid map body\";\n";
          out << "        }\n";
        } else {
          out << "        if (!::omnibuf::decode_scalar_map_body<" << wire_const_expr(mi.key_type)
              << ", " << wire_const_expr(mi.val_type) << ">(" << ident
              << ", mr.span(), &state)) [[unlikely]] {\n";
          out << "          return \"omnibuf: invalid map body\";\n";
          out << "        }\n";
        }
        out << "        pos = mr.next_pos;\n";
        out << "        break;\n";
        out << "      }\n";
        continue;
      }

      if (is_repeated) {
        const uint64_t case_tag = (fnum << 4) | omnibuf::WireArray;
        out << "      case " << case_tag << "ULL: {\n";
        out << "        if (depth + 1 > state.opts.max_depth) [[unlikely]] {\n";
        out << "          return \"omnibuf: max nesting depth exceeded\";\n";
        out << "        }\n";
        out << "        const auto ar = ::omnibuf::read_len_slice_fast(data, pos, 2);\n";
        out << "        if (!ar) [[unlikely]] return ar.err;\n";
        out << "        const auto body = ar.span();\n";
        out << "        const auto hdr = ::omnibuf::parse_array_header(body);\n";
        out << "        if (!hdr.ok || hdr.elem_wt != ::omnibuf::WireSubMsg) [[unlikely]] {\n";
        out << "          return \"omnibuf: invalid submsg array header\";\n";
        out << "        }\n";
        out << "        if (!state.charge_elements(hdr.count)) [[unlikely]] {\n";
        out << "          return \"omnibuf: max decoded elements exceeded\";\n";
        out << "        }\n";
        out << "        bool replace_sub = false;\n";
        out << "        if constexpr (ClearUnseen) {\n";
        out << "          if ((seen_words[" << word_idx << "] & " << bit_mask << "ULL) == 0) {\n";
        out << "            replace_sub = true;\n";
        out << "          }\n";
        out << "          seen_words[" << word_idx << "] |= " << bit_mask << "ULL;\n";
        out << "        }\n";
        out << "        size_t p = hdr.pos;\n";
        out << "        if (hdr.count <= 64u) [[likely]] {\n";
        out << "          if (replace_sub) {\n";
        out << "            const size_t existing_sz = " << ident << ".size();\n";
        out << "            const size_t reuse_n = std::min(existing_sz, hdr.count);\n";
        out << "            if (hdr.count != existing_sz) " << ident << ".resize(hdr.count);\n";
        out << "            auto* out_elems = " << ident << ".data();\n";
        out << "            for (size_t i = 0; i < reuse_n; ++i) {\n";
        out << "              const auto es = ::omnibuf::read_len_slice_fast(body, p, 0);\n";
        out << "              if (!es) [[unlikely]] return es.err;\n";
        out << "              const char* dr = out_elems[i].decode_omnibuf_raw(es.span(), depth + 2, false, false, state);\n";
        out << "              if (dr != nullptr) [[unlikely]] return dr;\n";
        out << "              p = es.next_pos;\n";
        out << "            }\n";
        out << "            for (size_t i = reuse_n; i < hdr.count; ++i) {\n";
        out << "              const auto es = ::omnibuf::read_len_slice_fast(body, p, 0);\n";
        out << "              if (!es) [[unlikely]] return es.err;\n";
        out << "              const char* dr = out_elems[i].template decode_omnibuf_impl<false>(es.span(), depth + 2, false, state);\n";
        out << "              if (dr != nullptr) [[unlikely]] return dr;\n";
        out << "              p = es.next_pos;\n";
        out << "            }\n";
        out << "          } else {\n";
        out << "            const size_t old_sz = " << ident << ".size();\n";
        out << "            " << ident << ".resize(old_sz + hdr.count);\n";
        out << "            auto* out_elems = " << ident << ".data() + old_sz;\n";
        out << "            for (size_t i = 0; i < hdr.count; ++i) {\n";
        out << "              const auto es = ::omnibuf::read_len_slice_fast(body, p, 0);\n";
        out << "              if (!es) [[unlikely]] return es.err;\n";
        out << "              const char* dr = out_elems[i].template decode_omnibuf_impl<false>(es.span(), depth + 2, false, state);\n";
        out << "              if (dr != nullptr) [[unlikely]] return dr;\n";
        out << "              p = es.next_pos;\n";
        out << "            }\n";
        out << "          }\n";
        out << "        } else {\n";
        out << "          if (replace_sub) " << ident << ".clear();\n";
        out << "          " << ident << ".reserve(::omnibuf::bounded_reserve_target(" << ident
            << ".capacity(), " << ident << ".size(), hdr.count));\n";
        out << "          for (size_t i = 0; i < hdr.count; ++i) {\n";
        out << "            const auto es = ::omnibuf::read_len_slice_fast(body, p, 0);\n";
        out << "            if (!es) [[unlikely]] return es.err;\n";
        out << "            auto& elem = " << ident << ".emplace_back();\n";
        out << "            const char* dr = elem.template decode_omnibuf_impl<false>(es.span(), depth + 2, false, state);\n";
        out << "            if (dr != nullptr) [[unlikely]] return dr;\n";
        out << "            p = es.next_pos;\n";
        out << "          }\n";
        out << "        }\n";
        out << "        if (p != body.size()) [[unlikely]] {\n";
        out << "          return \"omnibuf: trailing bytes in submsg array\";\n";
        out << "        }\n";
        out << "        pos = ar.next_pos;\n";
        out << "        break;\n";
        out << "      }\n";
        continue;
      }

      const uint64_t case_tag = (fnum << 4) | omnibuf::WireSubMsg;
      out << "      case " << case_tag << "ULL: {\n";
      out << "        const auto sr = ::omnibuf::read_len_slice_fast(data, pos, 0);\n";
      out << "        if (!sr) [[unlikely]] return sr.err;\n";
      emit_oneof_activate(idx, "        ");
      out << "        const bool merge_sub = merge || ((seen_words[" << word_idx << "] & "
          << bit_mask << "ULL) != 0);\n";
      out << "        seen_words[" << word_idx << "] |= " << bit_mask << "ULL;\n";
      out << "        const char* dr = nullptr;\n";
      out << "        if (!" << ident << ".has_value()) {\n";
      out << "          " << ident << ".emplace();\n";
      out << "          dr = " << ident
          << "->template decode_omnibuf_impl<false>(sr.span(), depth + 1, merge_sub, state);\n";
      out << "        } else {\n";
      out << "          dr = " << ident
          << "->decode_omnibuf_raw(sr.span(), depth + 1, merge_sub, false, state);\n";
      out << "        }\n";
      out << "        if (dr != nullptr) [[unlikely]] return dr;\n";
      out << "        pos = sr.next_pos;\n";
      out << "        break;\n";
      out << "      }\n";
      continue;
    }

    if (is_repeated) {
      const uint64_t case_tag = (fnum << 4) | omnibuf::WireArray;
      out << "      case " << case_tag << "ULL: {\n";
      out << "        if (depth + 1 > state.opts.max_depth) [[unlikely]] {\n";
      out << "          return \"omnibuf: max nesting depth exceeded\";\n";
      out << "        }\n";
      out << "        const auto ar = ::omnibuf::read_len_slice_fast(data, pos, 2);\n";
      out << "        if (!ar) [[unlikely]] return ar.err;\n";
      const bool reuse_elems = (f.type == FieldType::String || f.type == FieldType::Bytes);
      if (reuse_elems) {
        out << "        bool replace_arr = false;\n";
        out << "        if constexpr (ClearUnseen) {\n";
        out << "          if ((seen_words[" << word_idx << "] & " << bit_mask << "ULL) == 0) {\n";
        out << "            replace_arr = true;\n";
        out << "          }\n";
        out << "          seen_words[" << word_idx << "] |= " << bit_mask << "ULL;\n";
        out << "        }\n";
      } else {
        out << "        if constexpr (ClearUnseen) {\n";
        out << "          if ((seen_words[" << word_idx << "] & " << bit_mask << "ULL) == 0) {\n";
        out << "            " << ident << ".clear();\n";
        out << "          }\n";
        out << "          seen_words[" << word_idx << "] |= " << bit_mask << "ULL;\n";
        out << "        }\n";
      }
      switch (f.type) {
        case FieldType::String:
          out << "        if (!(replace_arr ? ::omnibuf::assign_string_arr_body(" << ident
              << ", ar.span(), &state) : ::omnibuf::append_string_arr_body(" << ident
              << ", ar.span(), &state))) [[unlikely]] return \"omnibuf: invalid string array\";\n";
          break;
        case FieldType::Bytes:
          out << "        if (!(replace_arr ? ::omnibuf::assign_bytes_arr_body(" << ident
              << ", ar.span(), &state) : ::omnibuf::append_bytes_arr_body(" << ident
              << ", ar.span(), &state))) [[unlikely]] return \"omnibuf: invalid bytes array\";\n";
          break;
        case FieldType::Bool:
          out << "        if (!::omnibuf::append_bool_arr_body(" << ident
              << ", ar.span(), &state)) [[unlikely]] return \"omnibuf: invalid bool array\";\n";
          break;
        case FieldType::Uint32:
        case FieldType::Uint64:
          out << "        if (!::omnibuf::append_uint_arr_body(" << ident
              << ", ar.span(), &state)) [[unlikely]] return \"omnibuf: invalid uint array\";\n";
          break;
        case FieldType::Int32:
        case FieldType::Sint32:
        case FieldType::Int64:
        case FieldType::Sint64:
        case FieldType::Enum:
          out << "        if (!::omnibuf::append_sint_arr_body(" << ident
              << ", ar.span(), &state)) [[unlikely]] return \"omnibuf: invalid sint array\";\n";
          break;
        case FieldType::Fixed32:
          out << "        if (!::omnibuf::append_fixed32_arr_body(" << ident
              << ", ar.span(), ::omnibuf::WireFixed32, &state)) [[unlikely]] return \"omnibuf: invalid fixed32 array\";\n";
          break;
        case FieldType::Sfixed32:
          out << "        if (!::omnibuf::append_fixed32_arr_body(" << ident
              << ", ar.span(), ::omnibuf::WireSfixed32, &state)) [[unlikely]] return \"omnibuf: invalid sfixed32 array\";\n";
          break;
        case FieldType::Float:
          out << "        if (!::omnibuf::append_fixed32_arr_body(" << ident
              << ", ar.span(), ::omnibuf::WireFloat32, &state)) [[unlikely]] return \"omnibuf: invalid float32 array\";\n";
          break;
        case FieldType::Fixed64:
          out << "        if (!::omnibuf::append_fixed64_arr_body(" << ident
              << ", ar.span(), ::omnibuf::WireFixed64, &state)) [[unlikely]] return \"omnibuf: invalid fixed64 array\";\n";
          break;
        case FieldType::Sfixed64:
          out << "        if (!::omnibuf::append_fixed64_arr_body(" << ident
              << ", ar.span(), ::omnibuf::WireSfixed64, &state)) [[unlikely]] return \"omnibuf: invalid sfixed64 array\";\n";
          break;
        case FieldType::Double:
          out << "        if (!::omnibuf::append_fixed64_arr_body(" << ident
              << ", ar.span(), ::omnibuf::WireFloat64, &state)) [[unlikely]] return \"omnibuf: invalid float64 array\";\n";
          break;
        default:
          break;
      }
      out << "        pos = ar.next_pos;\n";
      out << "        break;\n";
      out << "      }\n";
      continue;
    }

    const bool is_opt_scalar = is_explicit_optional_scalar(f, rec.is_proto2);
    const std::string cpp_t = scalar_cpp_type(f, catalog);

    if (f.type == FieldType::Bool) {
      const uint64_t tag_false = (fnum << 4) | omnibuf::WireBoolFalse;
      const uint64_t tag_true = (fnum << 4) | omnibuf::WireBoolTrue;
      out << "      case " << tag_false << "ULL: {\n";
      emit_oneof_activate(idx, "        ");
      out << "        " << ident << " = false;\n";
      out << "        if constexpr (ClearUnseen) seen_words[" << word_idx << "] |= " << bit_mask << "ULL;\n";
      out << "        break;\n";
      out << "      }\n";
      out << "      case " << tag_true << "ULL: {\n";
      emit_oneof_activate(idx, "        ");
      out << "        " << ident << " = true;\n";
      out << "        if constexpr (ClearUnseen) seen_words[" << word_idx << "] |= " << bit_mask << "ULL;\n";
      out << "        break;\n";
      out << "      }\n";
      continue;
    }

    const uint8_t wt = scalar_wire_const(f.type);
    const uint64_t case_tag = (fnum << 4) | wt;
    out << "      case " << case_tag << "ULL: {\n";
    switch (f.type) {
      case FieldType::Uint32:
      case FieldType::Uint64:
        out << "        uint64_t v = 0;\n";
        out << "        if (!::omnibuf::read_varint_fast(base, n, pos, v)) [[unlikely]] {\n";
        out << "          return \"omnibuf: truncated uint\";\n";
        out << "        }\n";
        emit_oneof_activate(idx, "        ");
        out << "        " << ident << " = static_cast<" << cpp_t << ">(v);\n";
        break;
      case FieldType::Int32:
      case FieldType::Sint32:
      case FieldType::Int64:
      case FieldType::Sint64:
      case FieldType::Enum:
        out << "        uint64_t v = 0;\n";
        out << "        if (!::omnibuf::read_varint_fast(base, n, pos, v)) [[unlikely]] {\n";
        out << "          return \"omnibuf: truncated sint\";\n";
        out << "        }\n";
        emit_oneof_activate(idx, "        ");
        if (f.type == FieldType::Enum) {
          out << "        " << ident << " = static_cast<" << cpp_t
              << ">(static_cast<int32_t>(::omnibuf::decode_zigzag(v)));\n";
        } else {
          out << "        " << ident << " = static_cast<" << cpp_t
              << ">(::omnibuf::decode_zigzag(v));\n";
        }
        break;
      case FieldType::Fixed32:
      case FieldType::Sfixed32:
      case FieldType::Float:
        out << "        if (n - pos < 4) [[unlikely]] return \"omnibuf: truncated 32-bit scalar\";\n";
        out << "        const uint32_t bits = ::omnibuf::read_u32_le(base + pos);\n";
        out << "        pos += 4;\n";
        emit_oneof_activate(idx, "        ");
        if (f.type == FieldType::Float) {
          out << "        " << ident << " = ::omnibuf::bits_to_float32(bits);\n";
        } else {
          out << "        " << ident << " = static_cast<" << cpp_t << ">(bits);\n";
        }
        break;
      case FieldType::Fixed64:
      case FieldType::Sfixed64:
      case FieldType::Double:
        out << "        if (n - pos < 8) [[unlikely]] return \"omnibuf: truncated 64-bit scalar\";\n";
        out << "        const uint64_t bits = ::omnibuf::read_u64_le(base + pos);\n";
        out << "        pos += 8;\n";
        emit_oneof_activate(idx, "        ");
        if (f.type == FieldType::Double) {
          out << "        " << ident << " = ::omnibuf::bits_to_float64(bits);\n";
        } else {
          out << "        " << ident << " = static_cast<" << cpp_t << ">(bits);\n";
        }
        break;
      case FieldType::String:
        out << "        const auto sr = ::omnibuf::read_str_slice_fast(data, pos);\n";
        out << "        if (!sr) [[unlikely]] return sr.err;\n";
        emit_oneof_activate(idx, "        ");
        if (is_opt_scalar) {
          out << "        if (" << ident << ".has_value()) {\n";
          out << "          " << ident
              << "->assign(reinterpret_cast<const char*>(sr.ptr), sr.len);\n";
          out << "        } else {\n";
          out << "          " << ident
              << ".emplace(reinterpret_cast<const char*>(sr.ptr), sr.len);\n";
          out << "        }\n";
        } else {
          out << "        " << ident
              << ".assign(reinterpret_cast<const char*>(sr.ptr), sr.len);\n";
        }
        out << "        pos = sr.next_pos;\n";
        break;
      case FieldType::Bytes:
        out << "        const auto br = ::omnibuf::read_len_slice_fast(data, pos, 0);\n";
        out << "        if (!br) [[unlikely]] return br.err;\n";
        emit_oneof_activate(idx, "        ");
        if (is_opt_scalar) {
          out << "        if (" << ident << ".has_value()) {\n";
          out << "          " << ident << "->assign(br.ptr, br.ptr + br.len);\n";
          out << "        } else {\n";
          out << "          " << ident << ".emplace(br.ptr, br.ptr + br.len);\n";
          out << "        }\n";
        } else {
          out << "        " << ident << ".assign(br.ptr, br.ptr + br.len);\n";
        }
        out << "        pos = br.next_pos;\n";
        break;
      default:
        break;
    }
    out << "        if constexpr (ClearUnseen) seen_words[" << word_idx << "] |= " << bit_mask << "ULL;\n";
    out << "        break;\n";
    out << "      }\n";
  }

  out << "      default: {\n";
  out << "        const uint32_t fnum = static_cast<uint32_t>(tag >> 4);\n";
  out << "        const uint8_t wt = static_cast<uint8_t>(tag & 0x0Fu);\n";
  out << "        if (fnum == 0) [[unlikely]] {\n";
  out << "          return \"omnibuf: invalid field number 0\";\n";
  out << "        }\n";
  out << "        auto sk = ::omnibuf::validate_value(data, pos, wt, depth, state);\n";
  out << "        if (!sk) [[unlikely]] return \"omnibuf: invalid unknown field\";\n";
  out << "        pos = sk.value();\n";
  out << "        break;\n";
  out << "      }\n";
  out << "    }\n";
  out << "  }\n";
  if (!msg.fields.empty() || !plan.real_oneofs.empty()) {
    out << "  if constexpr (ClearUnseen) {\n";
    if (!msg.fields.empty() && msg.fields.size() <= 64) {
      const uint64_t all_mask =
          (msg.fields.size() == 64) ? ~uint64_t{0} : ((uint64_t{1} << msg.fields.size()) - 1u);
      out << "  if ((seen_words[0] & " << all_mask << "ULL) != " << all_mask << "ULL) {\n";
    } else {
      out << "  {\n";
    }
    for (size_t idx = 0; idx < msg.fields.size(); ++idx) {
      const auto& f = msg.fields[idx];
      const bool is_opt_scalar = is_explicit_optional_scalar(f, rec.is_proto2);
      const size_t word_idx = idx >> 6;
      const uint64_t bit_mask = uint64_t{1} << (idx & 63u);
      out << "    if ((seen_words[" << word_idx << "] & " << bit_mask << "ULL) == 0) {\n";
      emit_clear_single_member(out, f, "this->" + plan.field_idents[idx], is_opt_scalar, catalog,
                               "      ");
      out << "    }\n";
    }
    for (const auto& ro : plan.real_oneofs) {
      out << "    if (";
      for (size_t j = 0; j < ro.field_indices.size(); ++j) {
        if (j > 0) out << " && ";
        const size_t fi = ro.field_indices[j];
        out << "(seen_words[" << (fi >> 6) << "] & " << (uint64_t{1} << (fi & 63u)) << "ULL) == 0";
      }
      out << ") {\n";
      out << "      this->" << ro.member_var << " = " << ro.enum_name << "::kNotSet;\n";
      out << "    }\n";
    }
    out << "  }\n";
    out << "  }\n";
  }
  out << "  return nullptr;\n";
  out << "}\n\n";
}

uint16_t field_expected_wire_mask(const FieldDescriptorProto& f, const TypeCatalog& catalog) {
  const bool is_repeated = (f.label == FieldLabel::Repeated);
  if (f.type == FieldType::Message) {
    const std::string target = trim_leading_dot(f.type_name);
    if (catalog.map_entries.contains(target)) {
      return static_cast<uint16_t>(uint16_t{1} << omnibuf::WireMap);
    }
    if (is_repeated) {
      return static_cast<uint16_t>(uint16_t{1} << omnibuf::WireArray);
    }
    return static_cast<uint16_t>(uint16_t{1} << omnibuf::WireSubMsg);
  }
  if (is_repeated) {
    return static_cast<uint16_t>(uint16_t{1} << omnibuf::WireArray);
  }
  if (f.type == FieldType::Bool) {
    return static_cast<uint16_t>((uint16_t{1} << omnibuf::WireBoolFalse) |
                                 (uint16_t{1} << omnibuf::WireBoolTrue));
  }
  return static_cast<uint16_t>(uint16_t{1} << scalar_wire_const(f.type));
}

void emit_opaque_class(std::ostringstream& cls_out,
                       std::ostringstream& out_of_line_out,
                       const MessagePlan& plan,
                       const TypeCatalog& catalog) {
  const MessageRecord& rec = *plan.rec;
  const DescriptorProto& msg = *rec.desc;
  const std::string& cls = rec.opaque_ident;

  const size_t num_fields = msg.fields.size();
  const size_t dirty_words = std::max<size_t>(1, (num_fields + 63) / 64);

  auto is_heap_dirty_field = [&](size_t idx) noexcept {
    const auto& f = msg.fields[idx];
    return f.label == FieldLabel::Repeated || f.type == FieldType::Message ||
           f.type == FieldType::String || f.type == FieldType::Bytes ||
           is_explicit_optional_scalar(f, rec.is_proto2);
  };

  auto is_singular_submsg_field = [&](size_t idx) {
    const auto& f = msg.fields[idx];
    return f.type == FieldType::Message && f.label != FieldLabel::Repeated &&
           !catalog.map_entries.contains(trim_leading_dot(f.type_name));
  };

  auto dirty_var_name = [&](const FieldDescriptorProto& f) {
    return safe_join_ident(safe_join_ident("f_", sanitize_basic_ident(f.name)), "_");
  };

  auto dirty_cache_var_name = [&](const FieldDescriptorProto& f) {
    return safe_join_ident(safe_join_ident("c_", sanitize_basic_ident(f.name)), "_");
  };

  cls_out << "class " << cls << " {\n";
  cls_out << " public:\n";
  cls_out << "  " << cls << "() = default;\n";
  cls_out << "  explicit " << cls << "(std::span<const uint8_t> raw) noexcept : raw_view_(raw) {}\n";
  cls_out << "  explicit " << cls << "(std::vector<uint8_t> owned)\n";
  cls_out << "      : backing_(std::make_shared<const std::vector<uint8_t>>(std::move(owned))) {\n";
  cls_out << "    raw_view_ = *backing_;\n";
  cls_out << "  }\n";
  cls_out << "  " << cls
          << "(std::span<const uint8_t> raw, std::shared_ptr<const std::vector<uint8_t>> backing,\n";
  cls_out << "         std::shared_ptr<::omnibuf::OpaqueArena> arena) noexcept\n";
  cls_out << "      : raw_view_(raw), backing_(std::move(backing)), arena_(std::move(arena)) {}\n";
  cls_out << "  " << cls << "(const " << cls << "& other)\n";
  cls_out << "      : raw_view_(other.raw_view_),\n";
  cls_out << "        backing_(other.backing_),\n";
  cls_out << "        arena_(other.arena_),\n";
  cls_out << "        dirty_(other.dirty_),\n";
  cls_out << "        dirty_scalars_(other.dirty_scalars_),\n";
  cls_out << "        dirty_heap_(other.dirty_heap_ ? std::make_unique<DirtyHeap>(*other.dirty_heap_)\n";
  cls_out << "                                      : nullptr) {}\n";
  cls_out << "  " << cls << "& operator=(const " << cls << "& other) {\n";
  cls_out << "    if (this != &other) {\n";
  cls_out << "      *this = " << cls << "(other);\n";
  cls_out << "    }\n";
  cls_out << "    return *this;\n";
  cls_out << "  }\n";
  cls_out << "  " << cls << "(" << cls << "&&) noexcept = default;\n";
  cls_out << "  " << cls << "& operator=(" << cls << "&&) noexcept = default;\n";
  cls_out << "  ~" << cls << "() noexcept {\n";
  cls_out << "    if (dirty_heap_) [[unlikely]] destroy_dirty_heap_();\n";
  cls_out << "  }\n\n";

  cls_out << "  void unmarshal(std::span<const uint8_t> raw) noexcept {\n";
  cls_out << "    backing_.reset();\n";
  cls_out << "    arena_.reset();\n";
  cls_out << "    raw_view_ = raw;\n";
  cls_out << "    dirty_.fill(0);\n";
  cls_out << "    dirty_scalars_ = {};\n";
  cls_out << "    dirty_heap_.reset();\n";
  cls_out << "    dir_state_ = 0;\n";
  cls_out << "  }\n\n";

  cls_out << "  [[nodiscard]] std::span<const uint8_t> raw() const noexcept {\n";
  cls_out << "    return raw_view_;\n";
  cls_out << "  }\n\n";

  cls_out << "  [[nodiscard]] ::omnibuf::Result<void> validate(::omnibuf::DecodeOptions opts = {}) const {\n";
  cls_out << "    const auto pkt = raw();\n";
  cls_out << "    if (pkt.size() > opts.max_message_bytes) {\n";
  cls_out << "      return ::omnibuf::Error{\"omnibuf: message exceeds max_message_bytes\"};\n";
  cls_out << "    }\n";
  cls_out << "    ::omnibuf::DecodeState state{opts, 0};\n";
  cls_out << "    return ::omnibuf::validate_message_bytes(pkt, 0, state);\n";
  cls_out << "  }\n\n";

  for (size_t idx = 0; idx < msg.fields.size(); ++idx) {
    const auto& f = msg.fields[idx];
    const std::string dirty_var = dirty_var_name(f);
    const std::string heap_ref = "dirty_heap_->" + dirty_var;
    const std::string heap_mut = "ensure_dirty_heap()." + dirty_var;
    const std::string scalar_ref = "dirty_scalars_." + dirty_var;
    const uint32_t fnum = f.number;
    const bool is_repeated = (f.label == FieldLabel::Repeated);
    const bool is_opt_scalar = is_explicit_optional_scalar(f, rec.is_proto2);
    const bool is_oneof = is_real_oneof_field(f);
    const std::string oneof_group_ref =
        is_oneof ? ("kOneofGroup_" + std::to_string(plan.oneof_idx_to_plan.at(*f.oneof_index)) + "_")
                 : "";

    auto emit_dirty_oneof_siblings = [&](std::ostringstream& os, std::string_view ind) {
      if (!is_oneof) return;
      const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
      for (size_t sib_fi : ro.field_indices) {
        if (sib_fi == idx) continue;
        os << ind << "mark_dirty_ord_(" << sib_fi << "u);\n";
        if (is_singular_submsg_field(sib_fi)) {
          os << ind << "if (dirty_heap_) dirty_heap_->" << dirty_cache_var_name(msg.fields[sib_fi])
             << ".reset();\n";
        }
      }
      os << ind << "dirty_scalars_.oneof_" << ro.oneof_index << "_active_ = " << fnum << "u;\n";
    };

    if (f.type == FieldType::Message) {
      const std::string target = trim_leading_dot(f.type_name);
      auto map_it = catalog.map_entries.find(target);
      if (map_it != catalog.map_entries.end()) {
        const auto& mi = map_it->second;
        const std::string m_type = map_cpp_type(mi, catalog);
        const std::string k_cpp = scalar_cpp_type_for_kind(mi.key_type, "", catalog);
        const std::string k_param =
            (mi.key_type == FieldType::String) ? "std::string_view" : k_cpp;

        if (mi.val_type == FieldType::Message) {
          const std::string v_opaque = resolve_cpp_opaque(mi.val_type_name, catalog);
          cls_out << "  [[nodiscard]] std::pair<" << v_opaque << ", bool> lookup_" << f.name << "("
                  << k_param << " key) const;\n";
          out_of_line_out << "inline std::pair<" << v_opaque << ", bool> " << cls << "::lookup_"
                          << f.name << "(" << k_param << " key) const {\n";
          out_of_line_out << "  if (is_dirty_ord_(" << idx << "u)) {\n";
          if (mi.key_type == FieldType::String) {
            out_of_line_out << "    auto it = " << heap_ref << ".find(std::string(key));\n";
          } else {
            out_of_line_out << "    auto it = " << heap_ref << ".find(key);\n";
          }
          out_of_line_out << "    if (it == " << heap_ref << ".end()) return {" << v_opaque
                          << "{}, false};\n";
          out_of_line_out << "    const auto& sp = ensure_arena().retain_ephemeral(it->second.marshal_omnibuf());\n";
          out_of_line_out << "    return {" << v_opaque << "(*sp, sp, arena_), true};\n";
          out_of_line_out << "  }\n";
          out_of_line_out << "  const auto [sl, ok] = ::omnibuf::lookup_submsg_map_slice<"
                          << wire_const_expr(mi.key_type) << ", " << k_cpp << ">(raw(), " << fnum
                          << "u, key);\n";
          out_of_line_out << "  return ok ? std::pair<" << v_opaque << ", bool>{" << v_opaque
                          << "(sl, backing_, arena_), true} : std::pair<" << v_opaque << ", bool>{"
                          << v_opaque << "{}, false};\n";
          out_of_line_out << "}\n\n";

          cls_out << "  [[nodiscard]] " << m_type << " get_" << f.name << "() const {\n";
          cls_out << "    if (is_dirty_ord_(" << idx << "u)) return " << heap_ref << ";\n";
          cls_out << "    ::omnibuf::DecodeState state{};\n";
          cls_out << "    return ::omnibuf::read_submsg_map<" << wire_const_expr(mi.key_type)
                  << ", " << m_type << ">(raw(), " << fnum
                  << "u, [&state](std::span<const uint8_t> sb, auto& sv) {\n";
          cls_out << "      return sv.decode_omnibuf_raw(sb, 2, false, true, state) == nullptr;\n";
          cls_out << "    }, &state).first;\n";
          cls_out << "  }\n";

          cls_out << "  [[nodiscard]] ::omnibuf::Result<" << m_type << "> try_get_" << f.name
                  << "() const {\n";
          cls_out << "    if (is_dirty_ord_(" << idx << "u)) return " << heap_ref << ";\n";
          cls_out << "    ::omnibuf::DecodeState state{};\n";
          cls_out << "    return ::omnibuf::try_read_submsg_map<" << wire_const_expr(mi.key_type)
                  << ", " << m_type << ">(raw(), " << fnum
                  << "u, [&state](std::span<const uint8_t> sb, auto& sv) {\n";
          cls_out << "      return sv.decode_omnibuf_raw(sb, 2, false, true, state) == nullptr;\n";
          cls_out << "    }, &state);\n";
          cls_out << "  }\n";
        } else {
          const std::string v_cpp =
              scalar_cpp_type_for_kind(mi.val_type, mi.val_type_name, catalog);
          cls_out << "  [[nodiscard]] std::pair<" << v_cpp << ", bool> lookup_" << f.name << "("
                  << k_param << " key) const {\n";
          cls_out << "    if (is_dirty_ord_(" << idx << "u)) {\n";
          if (mi.key_type == FieldType::String) {
            cls_out << "      auto it = " << heap_ref << ".find(std::string(key));\n";
          } else {
            cls_out << "      auto it = " << heap_ref << ".find(key);\n";
          }
          cls_out << "      if (it == " << heap_ref << ".end()) return {" << v_cpp
                  << "{}, false};\n";
          cls_out << "      return {it->second, true};\n";
          cls_out << "    }\n";
          cls_out << "    return ::omnibuf::lookup_scalar_map<" << wire_const_expr(mi.key_type)
                  << ", " << wire_const_expr(mi.val_type) << ", " << k_cpp << ", " << v_cpp
                  << ">(raw(), " << fnum << "u, key);\n";
          cls_out << "  }\n";

          cls_out << "  [[nodiscard]] " << m_type << " get_" << f.name << "() const {\n";
          cls_out << "    if (is_dirty_ord_(" << idx << "u)) return " << heap_ref << ";\n";
          cls_out << "    ::omnibuf::DecodeState state{};\n";
          cls_out << "    return ::omnibuf::read_scalar_map<" << wire_const_expr(mi.key_type)
                  << ", " << wire_const_expr(mi.val_type) << ", " << m_type << ">(raw(), " << fnum
                  << "u, &state).first;\n";
          cls_out << "  }\n";

          cls_out << "  [[nodiscard]] ::omnibuf::Result<" << m_type << "> try_get_" << f.name
                  << "() const {\n";
          cls_out << "    if (is_dirty_ord_(" << idx << "u)) return " << heap_ref << ";\n";
          cls_out << "    ::omnibuf::DecodeState state{};\n";
          cls_out << "    return ::omnibuf::try_read_scalar_map<" << wire_const_expr(mi.key_type)
                  << ", " << wire_const_expr(mi.val_type) << ", " << m_type << ">(raw(), " << fnum
                  << "u, &state);\n";
          cls_out << "  }\n";
        }

        cls_out << "  void set_" << f.name << "(" << m_type << " v) {\n";
        cls_out << "    " << heap_mut << " = std::move(v);\n";
        cls_out << "    mark_dirty_ord_(" << idx << "u);\n";
        cls_out << "  }\n\n";
        continue;
      }

      const std::string sub_cpp = resolve_cpp_message(f.type_name, catalog);
      const std::string sub_opaque = resolve_cpp_opaque(f.type_name, catalog);

      if (is_repeated) {
        cls_out << "  [[nodiscard]] size_t " << f.name << "_len() const noexcept {\n";
        cls_out << "    if (is_dirty_ord_(" << idx << "u)) return " << heap_ref << ".size();\n";
        cls_out << "    return ::omnibuf::submsg_arr_len(raw(), " << fnum << "u);\n";
        cls_out << "  }\n";

        cls_out << "  [[nodiscard]] " << sub_opaque << " get_" << f.name << "(size_t idx) const;\n";
        out_of_line_out << "inline " << sub_opaque << " " << cls << "::get_" << f.name
                        << "(size_t idx) const {\n";
        out_of_line_out << "  if (is_dirty_ord_(" << idx << "u)) {\n";
        out_of_line_out << "    if (idx < " << heap_ref << ".size()) {\n";
        out_of_line_out << "      const auto& sp = ensure_arena().retain_ephemeral(" << heap_ref
                        << "[idx].marshal_omnibuf());\n";
        out_of_line_out << "      return " << sub_opaque << "(*sp, sp, arena_);\n";
        out_of_line_out << "    }\n";
        out_of_line_out << "    return " << sub_opaque << "{};\n";
        out_of_line_out << "  }\n";
        out_of_line_out << "  const auto [elem, ok] = ::omnibuf::read_submsg_arr_elem(raw(), "
                        << fnum << "u, idx);\n";
        out_of_line_out << "  return ok ? " << sub_opaque << "(elem, backing_, arena_) : "
                        << sub_opaque << "{};\n";
        out_of_line_out << "}\n\n";

        cls_out << "  void set_" << f.name << "(std::vector<" << sub_cpp << "> v) {\n";
        cls_out << "    " << heap_mut << " = std::move(v);\n";
        cls_out << "    mark_dirty_ord_(" << idx << "u);\n";
        cls_out << "  }\n\n";
        continue;
      }

      cls_out << "  [[nodiscard]] " << sub_opaque << " get_" << f.name << "() const;\n";
      cls_out << "  [[nodiscard]] ::omnibuf::Result<std::optional<" << sub_opaque << ">> try_get_"
              << f.name << "() const;\n";

      out_of_line_out << "inline " << sub_opaque << " " << cls << "::get_" << f.name
                      << "() const {\n";
      out_of_line_out << "  if (is_dirty_ord_(" << idx << "u)) {\n";
      if (is_oneof) {
        const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
        out_of_line_out << "    if (dirty_scalars_.oneof_" << ro.oneof_index
                        << "_active_ != " << fnum << "u) return " << sub_opaque << "{};\n";
      }
      const std::string cache_var = dirty_cache_var_name(f);
      const std::string cache_ref = "dirty_heap_->" + cache_var;

      out_of_line_out << "    if (" << heap_ref << ".has_value()) {\n";
      out_of_line_out << "      if (!" << cache_ref << ") {\n";
      out_of_line_out << "        " << cache_ref
                      << " = std::make_shared<const std::vector<uint8_t>>(" << heap_ref
                      << "->marshal_omnibuf());\n";
      out_of_line_out << "      }\n";
      out_of_line_out << "      const auto& sp = " << cache_ref << ";\n";
      out_of_line_out << "      return " << sub_opaque << "(*sp, sp, arena_);\n";
      out_of_line_out << "    }\n";
      out_of_line_out << "    return " << sub_opaque << "{};\n";
      out_of_line_out << "  }\n";
      out_of_line_out << "  const auto pkt = raw();\n";
      if (is_oneof) {
        out_of_line_out << "  auto r = ::omnibuf::read_oneof_submsg(pkt, " << fnum << "u, "
                        << oneof_group_ref << ", false);\n";
        out_of_line_out << "  if (!r.valid || r.count == 0) return " << sub_opaque << "{};\n";
        out_of_line_out << "  if (r.count == 1) return " << sub_opaque
                        << "(r.single, backing_, arena_);\n";
        out_of_line_out << "  const auto& sp = ensure_arena().store(pkt.data(), pkt.size(), "
                        << fnum << "u, std::move(r.merged));\n";
        out_of_line_out << "  return " << sub_opaque << "(*sp, sp, arena_);\n";
      } else {
        out_of_line_out << "  const auto first = ::omnibuf::next_container_field_fast(pkt, 0, " << fnum
                        << "u, ::omnibuf::WireSubMsg, 0);\n";
        out_of_line_out << "  if (!first.valid || !first.matched) return " << sub_opaque << "{};\n";
        out_of_line_out
            << "  const auto second = ::omnibuf::next_container_field_fast(pkt, first.next_pos, " << fnum
            << "u, ::omnibuf::WireSubMsg, 0);\n";
        out_of_line_out << "  if (!second.valid) return " << sub_opaque << "{};\n";
        out_of_line_out << "  if (!second.matched) {\n";
        out_of_line_out << "    if (!backing_ && !arena_) [[likely]] return " << sub_opaque
                        << "(first.body);\n";
        out_of_line_out << "    return " << sub_opaque << "(first.body, backing_, arena_);\n";
        out_of_line_out << "  }\n";
        out_of_line_out << "  if (arena_) {\n";
        out_of_line_out << "    if (const auto* cached = arena_->find(pkt.data(), pkt.size(), "
                        << fnum << "u)) {\n";
        out_of_line_out << "      return " << sub_opaque << "(**cached, *cached, arena_);\n";
        out_of_line_out << "    }\n";
        out_of_line_out << "  }\n";
        out_of_line_out << "  auto [merged, ok] = ::omnibuf::read_submsg(pkt, " << fnum << "u);\n";
        out_of_line_out << "  if (!ok) return " << sub_opaque << "{};\n";
        out_of_line_out << "  const auto& sp = ensure_arena().store(pkt.data(), pkt.size(), "
                        << fnum << "u, std::move(merged));\n";
        out_of_line_out << "  return " << sub_opaque << "(*sp, sp, arena_);\n";
      }
      out_of_line_out << "}\n\n";

      out_of_line_out << "inline ::omnibuf::Result<std::optional<" << sub_opaque << ">> " << cls
                      << "::try_get_" << f.name << "() const {\n";
      out_of_line_out << "  if (is_dirty_ord_(" << idx << "u)) {\n";
      if (is_oneof) {
        const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
        out_of_line_out << "    if (dirty_scalars_.oneof_" << ro.oneof_index
                        << "_active_ != " << fnum << "u) return std::optional<" << sub_opaque
                        << ">{std::nullopt};\n";
      }
      out_of_line_out << "    if (" << heap_ref << ".has_value()) {\n";
      out_of_line_out << "      if (!" << cache_ref << ") {\n";
      out_of_line_out << "        auto mb = " << heap_ref << "->try_marshal_omnibuf();\n";
      out_of_line_out << "        if (!mb) return ::omnibuf::Error{mb.error()};\n";
      out_of_line_out << "        " << cache_ref
                      << " = std::make_shared<const std::vector<uint8_t>>(std::move(mb.value()));\n";
      out_of_line_out << "      }\n";
      out_of_line_out << "      const auto& sp = " << cache_ref << ";\n";
      out_of_line_out << "      return std::optional<" << sub_opaque << ">{" << sub_opaque
                      << "(*sp, sp, arena_)};\n";
      out_of_line_out << "    }\n";
      out_of_line_out << "    return std::optional<" << sub_opaque << ">{std::nullopt};\n";
      out_of_line_out << "  }\n";
      out_of_line_out << "  const auto pkt = raw();\n";
      if (is_oneof) {
        out_of_line_out << "  auto r = ::omnibuf::read_oneof_submsg(pkt, " << fnum << "u, "
                        << oneof_group_ref << ", true);\n";
        out_of_line_out
            << "  if (!r.valid) return ::omnibuf::Error{\"omnibuf: corrupt packet\"};\n";
        out_of_line_out << "  if (r.count == 0) return std::optional<" << sub_opaque
                        << ">{std::nullopt};\n";
        out_of_line_out << "  if (r.count == 1) return std::optional<" << sub_opaque << ">{"
                        << sub_opaque << "(r.single, backing_, arena_)};\n";
        out_of_line_out << "  const auto& sp = ensure_arena().store(pkt.data(), pkt.size(), "
                        << fnum << "u, std::move(r.merged));\n";
        out_of_line_out << "  return std::optional<" << sub_opaque << ">{" << sub_opaque
                        << "(*sp, sp, arena_)};\n";
      } else {
        out_of_line_out << "  auto sr = ::omnibuf::try_read_submsg(pkt, " << fnum << "u);\n";
        out_of_line_out << "  if (!sr) return ::omnibuf::Error{sr.error()};\n";
        out_of_line_out << "  if (!sr.value().has_value()) return std::optional<" << sub_opaque
                        << ">{std::nullopt};\n";
        out_of_line_out << "  const auto& sp = ensure_arena().store(pkt.data(), pkt.size(), "
                        << fnum << "u, std::move(*sr.value()));\n";
        out_of_line_out << "  return std::optional<" << sub_opaque << ">{" << sub_opaque
                        << "(*sp, sp, arena_)};\n";
      }
      out_of_line_out << "}\n\n";

      const std::string param_box =
          plan.field_uses_box[idx] ? ("::omnibuf::Box<" + sub_cpp + ">")
                                   : ("std::optional<" + sub_cpp + ">");
      cls_out << "  void set_" << f.name << "(" << param_box << " v) {\n";
      emit_dirty_oneof_siblings(cls_out, "    ");
      if (is_oneof) {
        const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
        cls_out << "    if (!v.has_value()) dirty_scalars_.oneof_" << ro.oneof_index
                << "_active_ = 0u;\n";
      }
      cls_out << "    auto& dh = ensure_dirty_heap();\n";
      cls_out << "    dh." << cache_var << ".reset();\n";
      cls_out << "    dh." << dirty_var << " = std::move(v);\n";
      cls_out << "    mark_dirty_ord_(" << idx << "u);\n";
      cls_out << "  }\n\n";
      continue;
    }

    if (is_repeated) {
      const uint8_t elem_wt = scalar_wire_const(f.type);
      const std::string cpp_t = scalar_cpp_type(f, catalog);
      cls_out << "  [[nodiscard]] size_t " << f.name << "_len() const noexcept {\n";
      cls_out << "    if (is_dirty_ord_(" << idx << "u)) return " << heap_ref << ".size();\n";
      cls_out << "    return ::omnibuf::counted_arr_len(raw(), " << fnum << "u, "
              << static_cast<uint32_t>(elem_wt) << "u);\n";
      cls_out << "  }\n";

      auto emit_arr_lambda = [&](std::ostringstream& os) {
        switch (f.type) {
          case FieldType::String:
            os << "[&state](auto& v, auto b) { return ::omnibuf::append_string_arr_body(v, b, &state); }";
            break;
          case FieldType::Bytes:
            os << "[&state](auto& v, auto b) { return ::omnibuf::append_bytes_arr_body(v, b, &state); }";
            break;
          case FieldType::Bool:
            os << "[&state](auto& v, auto b) { return ::omnibuf::append_bool_arr_body(v, b, &state); }";
            break;
          case FieldType::Uint32:
          case FieldType::Uint64:
            os << "[&state](auto& v, auto b) { return ::omnibuf::append_uint_arr_body(v, b, &state); }";
            break;
          case FieldType::Int32:
          case FieldType::Sint32:
          case FieldType::Int64:
          case FieldType::Sint64:
          case FieldType::Enum:
            os << "[&state](auto& v, auto b) { return ::omnibuf::append_sint_arr_body(v, b, &state); }";
            break;
          case FieldType::Fixed32:
          case FieldType::Sfixed32:
          case FieldType::Float:
            os << "[&state](auto& v, auto b) { return ::omnibuf::append_fixed32_arr_body(v, b, "
               << static_cast<uint32_t>(elem_wt) << "u, &state); }";
            break;
          case FieldType::Fixed64:
          case FieldType::Sfixed64:
          case FieldType::Double:
          default:
            os << "[&state](auto& v, auto b) { return ::omnibuf::append_fixed64_arr_body(v, b, "
               << static_cast<uint32_t>(elem_wt) << "u, &state); }";
            break;
        }
      };

      cls_out << "  [[nodiscard]] std::vector<" << cpp_t << "> get_" << f.name << "() const {\n";
      cls_out << "    if (is_dirty_ord_(" << idx << "u)) return " << heap_ref << ";\n";
      cls_out << "    ::omnibuf::DecodeState state{};\n";
      cls_out << "    std::vector<" << cpp_t << "> dst;\n";
      cls_out << "    (void)::omnibuf::read_arrays_into(dst, raw(), " << fnum << "u, ";
      emit_arr_lambda(cls_out);
      cls_out << ");\n";
      cls_out << "    return dst;\n";
      cls_out << "  }\n";

      cls_out << "  [[nodiscard]] ::omnibuf::Result<std::vector<" << cpp_t << ">> try_get_"
              << f.name << "() const {\n";
      cls_out << "    if (is_dirty_ord_(" << idx << "u)) return " << heap_ref << ";\n";
      cls_out << "    ::omnibuf::DecodeState state{};\n";
      cls_out << "    return ::omnibuf::try_read_arrays<std::vector<" << cpp_t << ">>(raw(), "
              << fnum << "u, ";
      emit_arr_lambda(cls_out);
      cls_out << ");\n";
      cls_out << "  }\n";

      cls_out << "  void set_" << f.name << "(std::vector<" << cpp_t << "> v) {\n";
      cls_out << "    " << heap_mut << " = std::move(v);\n";
      cls_out << "    mark_dirty_ord_(" << idx << "u);\n";
      cls_out << "  }\n\n";
      continue;
    }

    const std::string cpp_t = scalar_cpp_type(f, catalog);

    auto emit_try_read_scalar_expr = [&](std::ostringstream& os) {
      const std::string fn_prefix = is_oneof ? "::omnibuf::try_read_oneof_" : "::omnibuf::try_read_";
      const std::string extra_arg = is_oneof ? (", " + oneof_group_ref) : "";
      switch (f.type) {
        case FieldType::Uint32:
        case FieldType::Uint64:
          os << fn_prefix << "uint(raw(), " << fnum << "u" << extra_arg << ")";
          break;
        case FieldType::Int32:
        case FieldType::Sint32:
        case FieldType::Int64:
        case FieldType::Sint64:
        case FieldType::Enum:
          os << fn_prefix << "sint(raw(), " << fnum << "u" << extra_arg << ")";
          break;
        case FieldType::Bool:
          os << fn_prefix << "bool(raw(), " << fnum << "u" << extra_arg << ")";
          break;
        case FieldType::Fixed32:
          os << fn_prefix << "fixed32(raw(), " << fnum << "u" << extra_arg << ")";
          break;
        case FieldType::Sfixed32:
          os << fn_prefix << "sfixed32(raw(), " << fnum << "u" << extra_arg << ")";
          break;
        case FieldType::Float:
          os << fn_prefix << "float32(raw(), " << fnum << "u" << extra_arg << ")";
          break;
        case FieldType::Fixed64:
          os << fn_prefix << "fixed64(raw(), " << fnum << "u" << extra_arg << ")";
          break;
        case FieldType::Sfixed64:
          os << fn_prefix << "sfixed64(raw(), " << fnum << "u" << extra_arg << ")";
          break;
        case FieldType::Double:
          os << fn_prefix << "float64(raw(), " << fnum << "u" << extra_arg << ")";
          break;
        case FieldType::String:
          os << fn_prefix << "string_view(raw(), " << fnum << "u" << extra_arg << ")";
          break;
        case FieldType::Bytes:
        default:
          os << fn_prefix << "bytes_view(raw(), " << fnum << "u" << extra_arg << ")";
          break;
      }
    };

    auto emit_dir_decode_scalar = [&](std::ostringstream& os, std::string_view ind, bool is_try) {
      os << ind << "const auto pkt = raw();\n";
      os << ind << "const size_t off = dir_offsets_[" << idx << "u];\n";
      switch (f.type) {
        case FieldType::Bool:
          os << ind << "(void)pkt;\n";
          os << ind << "return off != 0u;\n";
          break;
        case FieldType::Uint32:
        case FieldType::Uint64:
          os << ind << "const auto [v, vn] = ::omnibuf::decode_varint(pkt.subspan(off));\n";
          if (is_try) {
            os << ind << "if (vn == 0) return ::omnibuf::Error{\"omnibuf: truncated uint\"};\n";
          } else {
            os << ind << "if (vn == 0) return " << scalar_default_literal(f, catalog) << ";\n";
          }
          os << ind << "return static_cast<" << cpp_t << ">(v);\n";
          break;
        case FieldType::Int32:
        case FieldType::Sint32:
        case FieldType::Int64:
        case FieldType::Sint64:
          os << ind << "const auto [v, vn] = ::omnibuf::decode_varint(pkt.subspan(off));\n";
          if (is_try) {
            os << ind << "if (vn == 0) return ::omnibuf::Error{\"omnibuf: truncated sint\"};\n";
          } else {
            os << ind << "if (vn == 0) return " << scalar_default_literal(f, catalog) << ";\n";
          }
          os << ind << "return static_cast<" << cpp_t << ">(::omnibuf::decode_zigzag(v));\n";
          break;
        case FieldType::Enum:
          os << ind << "const auto [v, vn] = ::omnibuf::decode_varint(pkt.subspan(off));\n";
          if (is_try) {
            os << ind << "if (vn == 0) return ::omnibuf::Error{\"omnibuf: truncated sint\"};\n";
          } else {
            os << ind << "if (vn == 0) return " << scalar_default_literal(f, catalog) << ";\n";
          }
          os << ind << "return static_cast<" << cpp_t
             << ">(static_cast<int32_t>(::omnibuf::decode_zigzag(v)));\n";
          break;
        case FieldType::Fixed32:
        case FieldType::Sfixed32:
          os << ind << "if (pkt.size() - off < 4) return "
             << (is_try ? "::omnibuf::Error{\"omnibuf: truncated 32-bit scalar\"}"
                        : scalar_default_literal(f, catalog))
             << ";\n";
          os << ind << "return static_cast<" << cpp_t
             << ">(::omnibuf::read_u32_le(pkt.data() + off));\n";
          break;
        case FieldType::Float:
          os << ind << "if (pkt.size() - off < 4) return "
             << (is_try ? "::omnibuf::Error{\"omnibuf: truncated float32\"}"
                        : scalar_default_literal(f, catalog))
             << ";\n";
          os << ind << "return ::omnibuf::bits_to_float32(::omnibuf::read_u32_le(pkt.data() + off));\n";
          break;
        case FieldType::Fixed64:
        case FieldType::Sfixed64:
          os << ind << "if (pkt.size() - off < 8) return "
             << (is_try ? "::omnibuf::Error{\"omnibuf: truncated 64-bit scalar\"}"
                        : scalar_default_literal(f, catalog))
             << ";\n";
          os << ind << "return static_cast<" << cpp_t
             << ">(::omnibuf::read_u64_le(pkt.data() + off));\n";
          break;
        case FieldType::Double:
          os << ind << "if (pkt.size() - off < 8) return "
             << (is_try ? "::omnibuf::Error{\"omnibuf: truncated float64\"}"
                        : scalar_default_literal(f, catalog))
             << ";\n";
          os << ind << "return ::omnibuf::bits_to_float64(::omnibuf::read_u64_le(pkt.data() + off));\n";
          break;
        default:
          break;
      }
    };

    const std::string def_fn = default_fn_name(f);
    const std::string def_view_fn = default_view_fn_name(f);
    emit_delegating_default_helpers(cls_out, f, rec, catalog, "  ");

    if (is_opt_scalar) {
      cls_out << "  [[nodiscard]] ::omnibuf::Result<std::optional<" << cpp_t << ">> try_get_"
              << f.name << "() const {\n";
      if (f.type == FieldType::String) {
        cls_out << "    if (is_dirty_ord_(" << idx << "u)) {\n";
        cls_out << "      if (" << heap_ref << ".has_value() && !::omnibuf::is_valid_utf8(*"
                << heap_ref
                << ")) return ::omnibuf::Error{\"omnibuf: invalid UTF-8 in WireString\"};\n";
        cls_out << "      return " << heap_ref << ";\n";
        cls_out << "    }\n";
      } else {
        cls_out << "    if (is_dirty_ord_(" << idx << "u)) return " << heap_ref << ";\n";
      }
      cls_out << "    const uint8_t ds = ensure_dir_();\n";
      cls_out << "    if (ds == 3u) return ::omnibuf::Error{\"omnibuf: corrupt packet\"};\n";
      cls_out << "    if (ds == 2u) {\n";
      cls_out << "      if (!dir_has_(" << idx << "u)) return std::optional<" << cpp_t
              << ">{std::nullopt};\n";
      if (f.type == FieldType::String) {
        cls_out << "      const auto sr = ::omnibuf::read_str_slice_fast(raw(), dir_offsets_["
                << idx << "u]);\n";
        cls_out << "      if (!sr) return ::omnibuf::Error{sr.err};\n";
        cls_out << "      return std::optional<std::string>{std::string(reinterpret_cast<const char*>(sr.ptr), sr.len)};\n";
      } else if (f.type == FieldType::Bytes) {
        cls_out << "      const auto br = ::omnibuf::read_len_slice_fast(raw(), dir_offsets_["
                << idx << "u], 0);\n";
        cls_out << "      if (!br) return ::omnibuf::Error{br.err};\n";
        cls_out << "      return std::optional<std::vector<uint8_t>>{std::vector<uint8_t>(br.ptr, br.ptr + br.len)};\n";
      } else {
        cls_out << "      auto dec = [&]() -> ::omnibuf::Result<" << cpp_t << "> {\n";
        emit_dir_decode_scalar(cls_out, "        ", true);
        cls_out << "      }();\n";
        cls_out << "      if (!dec) return ::omnibuf::Error{dec.error()};\n";
        cls_out << "      return std::optional<" << cpp_t << ">{dec.value()};\n";
      }
      cls_out << "    }\n";
      cls_out << "    auto r = ";
      emit_try_read_scalar_expr(cls_out);
      cls_out << ";\n";
      cls_out << "    if (!r) return ::omnibuf::Error{r.error()};\n";
      cls_out << "    if (!r.value().has_value()) return std::optional<" << cpp_t
              << ">{std::nullopt};\n";
      if (f.type == FieldType::String) {
        cls_out << "    return std::optional<" << cpp_t << ">{std::string(*r.value())};\n";
      } else if (f.type == FieldType::Bytes) {
        cls_out << "    return std::optional<" << cpp_t
                << ">{std::vector<uint8_t>(r.value()->begin(), r.value()->end())};\n";
      } else if (f.type == FieldType::Enum) {
        cls_out << "    return std::optional<" << cpp_t << ">{static_cast<" << cpp_t
                << ">(static_cast<int32_t>(*r.value()))};\n";
      } else {
        cls_out << "    return std::optional<" << cpp_t << ">{static_cast<" << cpp_t
                << ">(*r.value())};\n";
      }
      cls_out << "  }\n";

      cls_out << "  [[nodiscard]] std::optional<" << cpp_t << "> get_" << f.name << "() const {\n";
      cls_out << "    auto r = try_get_" << f.name << "();\n";
      cls_out << "    return r ? std::move(r.value()) : std::optional<" << cpp_t
              << ">{std::nullopt};\n";
      cls_out << "  }\n";

      cls_out << "  [[nodiscard]] " << cpp_t << " "
              << safe_join_ident(safe_join_ident("get_", f.name), "_or_default") << "() const {\n";
      cls_out << "    auto v = get_" << f.name << "();\n";
      cls_out << "    return v.has_value() ? std::move(*v) : " << def_fn << "();\n";
      cls_out << "  }\n";

      cls_out << "  [[nodiscard]] ::omnibuf::Result<" << cpp_t << "> "
              << safe_join_ident(safe_join_ident("try_get_", f.name), "_or_default")
              << "() const {\n";
      cls_out << "    auto r = try_get_" << f.name << "();\n";
      cls_out << "    if (!r) return ::omnibuf::Error{r.error()};\n";
      cls_out << "    return r.value().has_value() ? std::move(*r.value()) : " << def_fn
              << "();\n";
      cls_out << "  }\n";

      if (f.type == FieldType::String) {
        cls_out << "  [[nodiscard]] std::string_view "
                << safe_join_ident(safe_join_ident("get_", f.name), "_view_or_default")
                << "() const {\n";
        cls_out << "    if (is_dirty_ord_(" << idx << "u)) {\n";
        cls_out << "      return " << heap_ref << ".has_value() ? std::string_view(*" << heap_ref
                << ") : " << def_view_fn << "();\n";
        cls_out << "    }\n";
        cls_out << "    if (dir_state_ == 2u) {\n";
        cls_out << "      if (!dir_has_(" << idx << "u)) return " << def_view_fn << "();\n";
        cls_out << "      const auto sr = ::omnibuf::read_str_slice_fast(raw(), dir_offsets_["
                << idx << "u]);\n";
        cls_out << "      return sr ? std::string_view(reinterpret_cast<const char*>(sr.ptr), sr.len) : "
                << def_view_fn << "();\n";
        cls_out << "    }\n";
        cls_out << "    const auto [sv, ok] = ::omnibuf::read_string_view(raw(), " << fnum
                << "u);\n";
        cls_out << "    return ok ? sv : " << def_view_fn << "();\n";
        cls_out << "  }\n";

        cls_out << "  [[nodiscard]] ::omnibuf::Result<std::string_view> "
                << safe_join_ident(safe_join_ident("try_get_", f.name), "_view_or_default")
                << "() const {\n";
        cls_out << "    if (is_dirty_ord_(" << idx << "u)) {\n";
        cls_out << "      if (!" << heap_ref << ".has_value()) return " << def_view_fn << "();\n";
        cls_out << "      if (!::omnibuf::is_valid_utf8(*" << heap_ref
                << ")) return ::omnibuf::Error{\"omnibuf: invalid UTF-8 in WireString\"};\n";
        cls_out << "      return std::string_view(*" << heap_ref << ");\n";
        cls_out << "    }\n";
        cls_out << "    const uint8_t ds = ensure_dir_();\n";
        cls_out << "    if (ds == 3u) return ::omnibuf::Error{\"omnibuf: corrupt packet\"};\n";
        cls_out << "    if (ds == 2u) {\n";
        cls_out << "      if (!dir_has_(" << idx << "u)) return " << def_view_fn << "();\n";
        cls_out << "      const auto sr = ::omnibuf::read_str_slice_fast(raw(), dir_offsets_["
                << idx << "u]);\n";
        cls_out << "      if (!sr) return ::omnibuf::Error{sr.err};\n";
        cls_out << "      return std::string_view(reinterpret_cast<const char*>(sr.ptr), sr.len);\n";
        cls_out << "    }\n";
        cls_out << "    auto r = ::omnibuf::try_read_string_view(raw(), " << fnum << "u);\n";
        cls_out << "    if (!r) return ::omnibuf::Error{r.error()};\n";
        cls_out << "    return r.value().value_or(" << def_view_fn << "());\n";
        cls_out << "  }\n";
      } else if (f.type == FieldType::Bytes) {
        cls_out << "  [[nodiscard]] std::span<const uint8_t> "
                << safe_join_ident(safe_join_ident("get_", f.name), "_view_or_default")
                << "() const {\n";
        cls_out << "    if (is_dirty_ord_(" << idx << "u)) {\n";
        cls_out << "      return " << heap_ref << ".has_value() ? std::span<const uint8_t>(*"
                << heap_ref << ") : " << def_view_fn << "();\n";
        cls_out << "    }\n";
        cls_out << "    if (dir_state_ == 2u) {\n";
        cls_out << "      if (!dir_has_(" << idx << "u)) return " << def_view_fn << "();\n";
        cls_out << "      const auto br = ::omnibuf::read_len_slice_fast(raw(), dir_offsets_["
                << idx << "u], 0);\n";
        cls_out << "      return br ? br.span() : " << def_view_fn << "();\n";
        cls_out << "    }\n";
        cls_out << "    const auto [sp, ok] = ::omnibuf::read_bytes_view(raw(), " << fnum
                << "u);\n";
        cls_out << "    return ok ? sp : " << def_view_fn << "();\n";
        cls_out << "  }\n";

        cls_out << "  [[nodiscard]] ::omnibuf::Result<std::span<const uint8_t>> "
                << safe_join_ident(safe_join_ident("try_get_", f.name), "_view_or_default")
                << "() const {\n";
        cls_out << "    if (is_dirty_ord_(" << idx << "u)) {\n";
        cls_out << "      return " << heap_ref << ".has_value() ? std::span<const uint8_t>(*"
                << heap_ref << ") : " << def_view_fn << "();\n";
        cls_out << "    }\n";
        cls_out << "    const uint8_t ds = ensure_dir_();\n";
        cls_out << "    if (ds == 3u) return ::omnibuf::Error{\"omnibuf: corrupt packet\"};\n";
        cls_out << "    if (ds == 2u) {\n";
        cls_out << "      if (!dir_has_(" << idx << "u)) return " << def_view_fn << "();\n";
        cls_out << "      const auto br = ::omnibuf::read_len_slice_fast(raw(), dir_offsets_["
                << idx << "u], 0);\n";
        cls_out << "      if (!br) return ::omnibuf::Error{br.err};\n";
        cls_out << "      return br.span();\n";
        cls_out << "    }\n";
        cls_out << "    auto r = ::omnibuf::try_read_bytes_view(raw(), " << fnum << "u);\n";
        cls_out << "    if (!r) return ::omnibuf::Error{r.error()};\n";
        cls_out << "    return r.value().value_or(" << def_view_fn << "());\n";
        cls_out << "  }\n";
      }

      cls_out << "  void set_" << f.name << "(std::optional<" << cpp_t << "> v) {\n";
      cls_out << "    " << heap_mut << " = std::move(v);\n";
      cls_out << "    mark_dirty_ord_(" << idx << "u);\n";
      cls_out << "  }\n\n";
      continue;
    }

    if (f.type == FieldType::String) {
      cls_out << "  [[nodiscard]] std::string_view get_" << f.name << "_view() const {\n";
      cls_out << "    if (is_dirty_ord_(" << idx << "u)) {\n";
      if (is_oneof) {
        const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
        cls_out << "      if (dirty_scalars_.oneof_" << ro.oneof_index << "_active_ != " << fnum
                << "u) return " << def_view_fn << "();\n";
      }
      cls_out << "      return " << heap_ref << ";\n";
      cls_out << "    }\n";
      cls_out << "    if (dir_state_ == 2u) {\n";
      cls_out << "      if (!dir_has_(" << idx << "u)) return " << def_view_fn << "();\n";
      cls_out << "      const auto sr = ::omnibuf::read_str_slice_fast(raw(), dir_offsets_[" << idx
              << "u]);\n";
      cls_out << "      return sr ? std::string_view(reinterpret_cast<const char*>(sr.ptr), sr.len) : "
              << def_view_fn << "();\n";
      cls_out << "    }\n";
      if (is_oneof) {
        cls_out << "    const auto [sv, ok] = ::omnibuf::read_oneof_string_view(raw(), " << fnum
                << "u, " << oneof_group_ref << ");\n";
      } else {
        cls_out << "    const auto [sv, ok] = ::omnibuf::read_string_view(raw(), " << fnum
                << "u);\n";
      }
      cls_out << "    return ok ? sv : " << def_view_fn << "();\n";
      cls_out << "  }\n";
      cls_out << "  [[nodiscard]] std::string get_" << f.name << "() const {\n";
      cls_out << "    const auto sv = get_" << f.name << "_view();\n";
      cls_out << "    return std::string(sv.data(), sv.size());\n";
      cls_out << "  }\n";
      cls_out << "  [[nodiscard]] ::omnibuf::Result<std::string_view> try_get_" << f.name
              << "_view() const {\n";
      cls_out << "    if (is_dirty_ord_(" << idx << "u)) {\n";
      if (is_oneof) {
        const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
        cls_out << "      if (dirty_scalars_.oneof_" << ro.oneof_index << "_active_ != " << fnum
                << "u) return " << def_view_fn << "();\n";
      }
      cls_out << "      if (!::omnibuf::is_valid_utf8(" << heap_ref
              << ")) return ::omnibuf::Error{\"omnibuf: invalid UTF-8 in WireString\"};\n";
      cls_out << "      return std::string_view(" << heap_ref << ");\n";
      cls_out << "    }\n";
      cls_out << "    const uint8_t ds = ensure_dir_();\n";
      cls_out << "    if (ds == 3u) return ::omnibuf::Error{\"omnibuf: corrupt packet\"};\n";
      cls_out << "    if (ds == 2u) {\n";
      cls_out << "      if (!dir_has_(" << idx << "u)) return " << def_view_fn << "();\n";
      cls_out << "      const auto sr = ::omnibuf::read_str_slice_fast(raw(), dir_offsets_[" << idx
              << "u]);\n";
      cls_out << "      if (!sr) return ::omnibuf::Error{sr.err};\n";
      cls_out << "      return std::string_view(reinterpret_cast<const char*>(sr.ptr), sr.len);\n";
      cls_out << "    }\n";
      cls_out << "    auto r = ";
      emit_try_read_scalar_expr(cls_out);
      cls_out << ";\n";
      cls_out << "    if (!r) return ::omnibuf::Error{r.error()};\n";
      cls_out << "    return r.value().value_or(" << def_view_fn << "());\n";
      cls_out << "  }\n";
      cls_out << "  [[nodiscard]] ::omnibuf::Result<std::string> try_get_" << f.name
              << "() const {\n";
      cls_out << "    auto r = try_get_" << f.name << "_view();\n";
      cls_out << "    if (!r) return ::omnibuf::Error{r.error()};\n";
      cls_out << "    return std::string(r.value().data(), r.value().size());\n";
      cls_out << "  }\n";
      cls_out << "  void set_" << f.name << "(std::string v) {\n";
      emit_dirty_oneof_siblings(cls_out, "    ");
      cls_out << "    " << heap_mut << " = std::move(v);\n";
      cls_out << "    mark_dirty_ord_(" << idx << "u);\n";
      cls_out << "  }\n\n";
      continue;
    }

    if (f.type == FieldType::Bytes) {
      cls_out << "  [[nodiscard]] std::span<const uint8_t> get_" << f.name
              << "_view() const {\n";
      cls_out << "    if (is_dirty_ord_(" << idx << "u)) {\n";
      if (is_oneof) {
        const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
        cls_out << "      if (dirty_scalars_.oneof_" << ro.oneof_index << "_active_ != " << fnum
                << "u) return " << def_view_fn << "();\n";
      }
      cls_out << "      return " << heap_ref << ";\n";
      cls_out << "    }\n";
      cls_out << "    if (dir_state_ == 2u) {\n";
      cls_out << "      if (!dir_has_(" << idx << "u)) return " << def_view_fn << "();\n";
      cls_out << "      const auto br = ::omnibuf::read_len_slice_fast(raw(), dir_offsets_[" << idx
              << "u], 0);\n";
      cls_out << "      return br ? br.span() : " << def_view_fn << "();\n";
      cls_out << "    }\n";
      if (is_oneof) {
        cls_out << "    const auto [sp, ok] = ::omnibuf::read_oneof_bytes_view(raw(), " << fnum
                << "u, " << oneof_group_ref << ");\n";
      } else {
        cls_out << "    const auto [sp, ok] = ::omnibuf::read_bytes_view(raw(), " << fnum
                << "u);\n";
      }
      cls_out << "    return ok ? sp : " << def_view_fn << "();\n";
      cls_out << "  }\n";
      cls_out << "  [[nodiscard]] std::vector<uint8_t> get_" << f.name << "() const {\n";
      cls_out << "    const auto sp = get_" << f.name << "_view();\n";
      cls_out << "    return std::vector<uint8_t>(sp.begin(), sp.end());\n";
      cls_out << "  }\n";
      cls_out << "  [[nodiscard]] ::omnibuf::Result<std::vector<uint8_t>> try_get_" << f.name
              << "() const {\n";
      cls_out << "    if (is_dirty_ord_(" << idx << "u)) {\n";
      if (is_oneof) {
        const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
        cls_out << "      if (dirty_scalars_.oneof_" << ro.oneof_index << "_active_ != " << fnum
                << "u) return " << def_fn << "();\n";
      }
      cls_out << "      return " << heap_ref << ";\n";
      cls_out << "    }\n";
      cls_out << "    const uint8_t ds = ensure_dir_();\n";
      cls_out << "    if (ds == 3u) return ::omnibuf::Error{\"omnibuf: corrupt packet\"};\n";
      cls_out << "    if (ds == 2u) {\n";
      cls_out << "      if (!dir_has_(" << idx << "u)) return " << def_fn << "();\n";
      cls_out << "      const auto br = ::omnibuf::read_len_slice_fast(raw(), dir_offsets_[" << idx
              << "u], 0);\n";
      cls_out << "      if (!br) return ::omnibuf::Error{br.err};\n";
      cls_out << "      return std::vector<uint8_t>(br.ptr, br.ptr + br.len);\n";
      cls_out << "    }\n";
      cls_out << "    auto r = ";
      emit_try_read_scalar_expr(cls_out);
      cls_out << ";\n";
      cls_out << "    if (!r) return ::omnibuf::Error{r.error()};\n";
      cls_out << "    if (!r.value().has_value()) return " << def_fn << "();\n";
      cls_out << "    return std::vector<uint8_t>(r.value()->begin(), r.value()->end());\n";
      cls_out << "  }\n";
      cls_out << "  void set_" << f.name << "(std::vector<uint8_t> v) {\n";
      emit_dirty_oneof_siblings(cls_out, "    ");
      cls_out << "    " << heap_mut << " = std::move(v);\n";
      cls_out << "    mark_dirty_ord_(" << idx << "u);\n";
      cls_out << "  }\n\n";
      continue;
    }

    cls_out << "  [[nodiscard]] " << cpp_t << " get_" << f.name << "() const {\n";
    cls_out << "    if (is_dirty_ord_(" << idx << "u)) {\n";
    if (is_oneof) {
      const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
      cls_out << "      if (dirty_scalars_.oneof_" << ro.oneof_index << "_active_ != " << fnum
              << "u) return " << def_fn << "();\n";
    }
    cls_out << "      return " << scalar_ref << ";\n";
    cls_out << "    }\n";
    cls_out << "    if (dir_state_ == 2u) {\n";
    cls_out << "      if (!dir_has_(" << idx << "u)) return " << def_fn << "();\n";
    emit_dir_decode_scalar(cls_out, "      ", false);
    cls_out << "    }\n";
    {
      const std::string fn_prefix = is_oneof ? "::omnibuf::read_oneof_" : "::omnibuf::read_";
      const std::string extra_arg = is_oneof ? (", " + oneof_group_ref) : "";
      switch (f.type) {
        case FieldType::Uint32:
        case FieldType::Uint64:
          cls_out << "    const auto [v, ok] = " << fn_prefix << "uint(raw(), " << fnum << "u"
                  << extra_arg << ");\n";
          cls_out << "    return ok ? static_cast<" << cpp_t << ">(v) : " << def_fn << "();\n";
          break;
        case FieldType::Int32:
        case FieldType::Sint32:
        case FieldType::Int64:
        case FieldType::Sint64:
          cls_out << "    const auto [v, ok] = " << fn_prefix << "sint(raw(), " << fnum << "u"
                  << extra_arg << ");\n";
          cls_out << "    return ok ? static_cast<" << cpp_t << ">(v) : " << def_fn << "();\n";
          break;
        case FieldType::Enum:
          cls_out << "    const auto [v, ok] = " << fn_prefix << "sint(raw(), " << fnum << "u"
                  << extra_arg << ");\n";
          cls_out << "    return ok ? static_cast<" << cpp_t << ">(static_cast<int32_t>(v)) : "
                  << def_fn << "();\n";
          break;
        case FieldType::Bool:
          cls_out << "    const auto [v, ok] = " << fn_prefix << "bool(raw(), " << fnum << "u"
                  << extra_arg << ");\n";
          cls_out << "    return ok ? v : " << def_fn << "();\n";
          break;
        case FieldType::Fixed32:
          cls_out << "    const auto [v, ok] = " << fn_prefix << "fixed32(raw(), " << fnum << "u"
                  << extra_arg << ");\n";
          cls_out << "    return ok ? v : " << def_fn << "();\n";
          break;
        case FieldType::Sfixed32:
          cls_out << "    const auto [v, ok] = " << fn_prefix << "sfixed32(raw(), " << fnum << "u"
                  << extra_arg << ");\n";
          cls_out << "    return ok ? v : " << def_fn << "();\n";
          break;
        case FieldType::Float:
          cls_out << "    const auto [v, ok] = " << fn_prefix << "float32(raw(), " << fnum << "u"
                  << extra_arg << ");\n";
          cls_out << "    return ok ? v : " << def_fn << "();\n";
          break;
        case FieldType::Fixed64:
          cls_out << "    const auto [v, ok] = " << fn_prefix << "fixed64(raw(), " << fnum << "u"
                  << extra_arg << ");\n";
          cls_out << "    return ok ? v : " << def_fn << "();\n";
          break;
        case FieldType::Sfixed64:
          cls_out << "    const auto [v, ok] = " << fn_prefix << "sfixed64(raw(), " << fnum << "u"
                  << extra_arg << ");\n";
          cls_out << "    return ok ? v : " << def_fn << "();\n";
          break;
        case FieldType::Double:
          cls_out << "    const auto [v, ok] = " << fn_prefix << "float64(raw(), " << fnum << "u"
                  << extra_arg << ");\n";
          cls_out << "    return ok ? v : " << def_fn << "();\n";
          break;
        default:
          cls_out << "    return " << def_fn << "();\n";
          break;
      }
    }
    cls_out << "  }\n";

    cls_out << "  [[nodiscard]] ::omnibuf::Result<" << cpp_t << "> try_get_" << f.name
            << "() const {\n";
    cls_out << "    if (is_dirty_ord_(" << idx << "u)) {\n";
    if (is_oneof) {
      const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
      cls_out << "      if (dirty_scalars_.oneof_" << ro.oneof_index << "_active_ != " << fnum
              << "u) return " << def_fn << "();\n";
    }
    cls_out << "      return " << scalar_ref << ";\n";
    cls_out << "    }\n";
    cls_out << "    const uint8_t ds = ensure_dir_();\n";
    cls_out << "    if (ds == 3u) return ::omnibuf::Error{\"omnibuf: corrupt packet\"};\n";
    cls_out << "    if (ds == 2u) {\n";
    cls_out << "      if (!dir_has_(" << idx << "u)) return " << def_fn << "();\n";
    emit_dir_decode_scalar(cls_out, "      ", true);
    cls_out << "    }\n";
    cls_out << "    auto r = ";
    emit_try_read_scalar_expr(cls_out);
    cls_out << ";\n";
    cls_out << "    if (!r) return ::omnibuf::Error{r.error()};\n";
    cls_out << "    if (!r.value().has_value()) return " << def_fn << "();\n";
    if (f.type == FieldType::Enum) {
      cls_out << "    return static_cast<" << cpp_t << ">(static_cast<int32_t>(*r.value()));\n";
    } else {
      cls_out << "    return static_cast<" << cpp_t << ">(*r.value());\n";
    }
    cls_out << "  }\n";

    cls_out << "  void set_" << f.name << "(" << cpp_t << " v) noexcept {\n";
    emit_dirty_oneof_siblings(cls_out, "    ");
    cls_out << "    " << scalar_ref << " = v;\n";
    cls_out << "    mark_dirty_ord_(" << idx << "u);\n";
    cls_out << "  }\n\n";
  }

  // try_marshal_append_into, marshal_append_into, try_marshal_into, marshal_into, try_marshal,
  // marshal_append, marshal
  cls_out << "  [[nodiscard]] ::omnibuf::Result<void> try_marshal_append_into(std::vector<uint8_t>& dst) const {\n";
  cls_out << "    detach_if_aliased_(dst);\n";
  cls_out << "    if (!any_dirty_()) {\n";
  cls_out << "      auto vr = validate();\n";
  cls_out << "      if (!vr) return vr;\n";
  cls_out << "      ::omnibuf::copy_packet_append(dst, raw());\n";
  cls_out << "      return ::omnibuf::Result<void>::success();\n";
  cls_out << "    }\n";
  cls_out << "    return ::omnibuf::detail::splice_fields_ordinal_into_impl<true>(\n";
  cls_out << "        dst, raw(), std::span<const uint64_t>(dirty_), " << num_fields
          << "u, &field_num_to_ordinal_,\n";
  cls_out << "        [this](std::vector<uint8_t>& b, size_t ord) -> const char* {\n";
  cls_out << "          return this->append_dirty_field_ord_(b, ord);\n";
  cls_out << "        });\n";
  cls_out << "  }\n\n";

  cls_out << "  void marshal_append_into(std::vector<uint8_t>& dst) const {\n";
  cls_out << "    detach_if_aliased_(dst);\n";
  cls_out << "    if (!any_dirty_()) {\n";
  cls_out << "      ::omnibuf::copy_packet_append(dst, raw());\n";
  cls_out << "      return;\n";
  cls_out << "    }\n";
  cls_out << "    auto res = ::omnibuf::detail::splice_fields_ordinal_into_impl<false>(\n";
  cls_out << "        dst, raw(), std::span<const uint64_t>(dirty_), " << num_fields
          << "u, &field_num_to_ordinal_,\n";
  cls_out << "        [this](std::vector<uint8_t>& b, size_t ord) -> const char* {\n";
  cls_out << "          return this->append_dirty_field_ord_(b, ord);\n";
  cls_out << "        });\n";
  cls_out << "    if (!res) throw std::invalid_argument(res.error());\n";
  cls_out << "  }\n\n";

  cls_out << "  [[nodiscard]] ::omnibuf::Result<void> try_marshal_into(std::vector<uint8_t>& dst) const {\n";
  cls_out << "    detach_if_aliased_(dst);\n";
  cls_out << "    dst.clear();\n";
  cls_out << "    return try_marshal_append_into(dst);\n";
  cls_out << "  }\n\n";

  cls_out << "  void marshal_into(std::vector<uint8_t>& dst) const {\n";
  cls_out << "    detach_if_aliased_(dst);\n";
  cls_out << "    dst.clear();\n";
  cls_out << "    if (!any_dirty_()) {\n";
  cls_out << "      ::omnibuf::copy_packet_append(dst, raw());\n";
  cls_out << "      return;\n";
  cls_out << "    }\n";
  cls_out << "    auto res = ::omnibuf::detail::splice_fields_ordinal_into_impl<false>(\n";
  cls_out << "        dst, raw(), std::span<const uint64_t>(dirty_), " << num_fields
          << "u, &field_num_to_ordinal_,\n";
  cls_out << "        [this](std::vector<uint8_t>& b, size_t ord) -> const char* {\n";
  cls_out << "          return this->append_dirty_field_ord_(b, ord);\n";
  cls_out << "        });\n";
  cls_out << "    if (!res) throw std::invalid_argument(res.error());\n";
  cls_out << "  }\n\n";

  cls_out << "  [[nodiscard]] ::omnibuf::Result<std::vector<uint8_t>> try_marshal() const {\n";
  cls_out << "    std::vector<uint8_t> dst;\n";
  cls_out << "    auto res = try_marshal_append_into(dst);\n";
  cls_out << "    if (!res) return ::omnibuf::Error{res.error()};\n";
  cls_out << "    return dst;\n";
  cls_out << "  }\n\n";

  cls_out << "  [[nodiscard]] std::vector<uint8_t> marshal_append(std::vector<uint8_t> dst = {}) const {\n";
  cls_out << "    marshal_append_into(dst);\n";
  cls_out << "    return dst;\n";
  cls_out << "  }\n\n";

  cls_out << "  [[nodiscard]] std::vector<uint8_t> marshal() const {\n";
  cls_out << "    return marshal_append();\n";
  cls_out << "  }\n\n";

  cls_out << " private:\n";
  cls_out << "  static constexpr int field_num_to_ordinal_(uint32_t fnum) noexcept {\n";
  cls_out << "    switch (fnum) {\n";
  for (size_t idx = 0; idx < msg.fields.size(); ++idx) {
    cls_out << "      case " << msg.fields[idx].number << "u: return " << idx << ";\n";
  }
  cls_out << "      default: return -1;\n";
  cls_out << "    }\n";
  cls_out << "  }\n\n";

  if (num_fields > 0) {
    cls_out << "  static constexpr std::array<::omnibuf::OpaqueFieldDirSpec, " << num_fields
            << "> kDirSpecs_ = {{\n";
    for (size_t idx = 0; idx < msg.fields.size(); ++idx) {
      const auto& f = msg.fields[idx];
      const uint16_t mask = field_expected_wire_mask(f, catalog);
      const int16_t og = is_real_oneof_field(f)
                             ? static_cast<int16_t>(plan.oneof_idx_to_plan.at(*f.oneof_index))
                             : static_cast<int16_t>(-1);
      const bool is_b = (f.label != FieldLabel::Repeated && f.type == FieldType::Bool);
      cls_out << "      {" << mask << "u, " << og << ", " << (is_b ? "true" : "false") << "},\n";
    }
    cls_out << "  }};\n\n";
  }

  for (size_t pi = 0; pi < plan.real_oneofs.size(); ++pi) {
    const auto& ro = plan.real_oneofs[pi];
    cls_out << "  static constexpr std::array<::omnibuf::OneofBranchSpec, "
            << ro.field_indices.size() << "> kOneofGroup_" << pi << "_ = {{\n";
    for (size_t fi : ro.field_indices) {
      const auto& f = msg.fields[fi];
      cls_out << "      {" << f.number << "u, " << field_expected_wire_mask(f, catalog) << "u},\n";
    }
    cls_out << "  }};\n\n";
  }

  cls_out << "  [[nodiscard]] const char* append_dirty_field_ord_(std::vector<uint8_t>& b, size_t ord) const;\n\n";

  out_of_line_out << "inline const char* " << cls
                  << "::append_dirty_field_ord_(std::vector<uint8_t>& b, size_t ord) const {\n";
  out_of_line_out << "  (void)this;\n";
  out_of_line_out << "  (void)b;\n";
  out_of_line_out << "  switch (ord) {\n";
  for (size_t idx = 0; idx < msg.fields.size(); ++idx) {
    const auto& f = msg.fields[idx];
    const std::string dirty_var = dirty_var_name(f);
    const bool use_heap = is_heap_dirty_field(idx);
    const std::string member_expr =
        use_heap ? ("dirty_heap_->" + dirty_var) : ("dirty_scalars_." + dirty_var);
    const bool is_opt_scalar = is_explicit_optional_scalar(f, rec.is_proto2);
    std::string oneof_guard;
    if (is_real_oneof_field(f)) {
      const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
      oneof_guard = "dirty_scalars_.oneof_" + std::to_string(ro.oneof_index) + "_active_ == " +
                    std::to_string(f.number) + "u";
    }
    out_of_line_out << "    case " << idx << "u: {\n";
    if (!use_heap) {
      // Zero-FastWriter stack path for scalar dirty fields (avoids 1 KiB FastWriter frame).
      const uint64_t fnum = f.number;
      const std::string ind = oneof_guard.empty() ? "      " : "        ";
      if (!oneof_guard.empty()) {
        out_of_line_out << "      if (" << oneof_guard << ") {\n";
      }
      out_of_line_out << ind << "uint8_t tmp[24];\n";
      out_of_line_out << ind << "uint8_t* p = tmp;\n";
      switch (f.type) {
        case FieldType::Uint32:
        case FieldType::Uint64: {
          const uint64_t tag = (fnum << 4) | omnibuf::WireUint;
          out_of_line_out << ind << "p = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(p);\n";
          out_of_line_out << ind << "p = ::omnibuf::write_varint_raw(p, static_cast<uint64_t>("
                          << member_expr << "));\n";
          break;
        }
        case FieldType::Int32:
        case FieldType::Sint32:
        case FieldType::Int64:
        case FieldType::Sint64: {
          const uint64_t tag = (fnum << 4) | omnibuf::WireSint;
          out_of_line_out << ind << "p = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(p);\n";
          out_of_line_out << ind
                          << "p = ::omnibuf::write_varint_raw(p, ::omnibuf::encode_zigzag(static_cast<int64_t>("
                          << member_expr << ")));\n";
          break;
        }
        case FieldType::Enum: {
          const uint64_t tag = (fnum << 4) | omnibuf::WireSint;
          out_of_line_out << ind << "p = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(p);\n";
          out_of_line_out << ind
                          << "p = ::omnibuf::write_varint_raw(p, ::omnibuf::encode_zigzag(static_cast<int64_t>(static_cast<int32_t>("
                          << member_expr << "))));\n";
          break;
        }
        case FieldType::Bool: {
          const uint64_t tag_false = (fnum << 4) | omnibuf::WireBoolFalse;
          const uint64_t tag_true = (fnum << 4) | omnibuf::WireBoolTrue;
          out_of_line_out << ind << "p = " << member_expr
                          << " ? ::omnibuf::write_const_varint_raw<" << tag_true
                          << "ULL>(p) : ::omnibuf::write_const_varint_raw<" << tag_false
                          << "ULL>(p);\n";
          break;
        }
        case FieldType::Fixed32:
        case FieldType::Sfixed32:
        case FieldType::Float: {
          const uint64_t tag = (fnum << 4) | scalar_wire_const(f.type);
          out_of_line_out << ind << "p = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(p);\n";
          if (f.type == FieldType::Float) {
            out_of_line_out << ind << "::omnibuf::write_u32_le(p, ::omnibuf::float32_to_bits("
                            << member_expr << "));\n";
          } else {
            out_of_line_out << ind << "::omnibuf::write_u32_le(p, static_cast<uint32_t>("
                            << member_expr << "));\n";
          }
          out_of_line_out << ind << "p += 4;\n";
          break;
        }
        case FieldType::Fixed64:
        case FieldType::Sfixed64:
        case FieldType::Double: {
          const uint64_t tag = (fnum << 4) | scalar_wire_const(f.type);
          out_of_line_out << ind << "p = ::omnibuf::write_const_varint_raw<" << tag << "ULL>(p);\n";
          if (f.type == FieldType::Double) {
            out_of_line_out << ind << "::omnibuf::write_u64_le(p, ::omnibuf::float64_to_bits("
                            << member_expr << "));\n";
          } else {
            out_of_line_out << ind << "::omnibuf::write_u64_le(p, static_cast<uint64_t>("
                            << member_expr << "));\n";
          }
          out_of_line_out << ind << "p += 8;\n";
          break;
        }
        default:
          break;
      }
      out_of_line_out << ind << "b.insert(b.end(), tmp, p);\n";
      if (!oneof_guard.empty()) {
        out_of_line_out << "      }\n";
      }
      out_of_line_out << "      return nullptr;\n";
    } else {
      out_of_line_out << "      if (!dirty_heap_) return nullptr;\n";
      out_of_line_out << "      ::omnibuf::FastWriter w(b, 128);\n";
      emit_try_encode_field_fast(out_of_line_out, f, member_expr, is_opt_scalar, oneof_guard,
                                 catalog, "w", "0", "true", "      ");
      out_of_line_out << "      w.finish();\n";
      out_of_line_out << "      return nullptr;\n";
    }
    out_of_line_out << "    }\n";
  }
  out_of_line_out << "    default:\n";
  out_of_line_out << "      return nullptr;\n";
  out_of_line_out << "  }\n";
  out_of_line_out << "}\n\n";

  cls_out << "  [[nodiscard]] bool is_dirty_ord_(size_t ord) const noexcept {\n";
  cls_out << "    const size_t w = ord >> 6;\n";
  cls_out << "    return w < dirty_.size() && ((dirty_[w] >> (ord & 63u)) & 1u) != 0;\n";
  cls_out << "  }\n";
  cls_out << "  void mark_dirty_ord_(size_t ord) noexcept {\n";
  cls_out << "    const size_t w = ord >> 6;\n";
  cls_out << "    if (w < dirty_.size()) dirty_[w] |= (uint64_t{1} << (ord & 63u));\n";
  cls_out << "  }\n";
  cls_out << "  [[nodiscard]] bool any_dirty_() const noexcept {\n";
  cls_out << "    for (uint64_t w : dirty_) {\n";
  cls_out << "      if (w != 0) return true;\n";
  cls_out << "    }\n";
  cls_out << "    return false;\n";
  cls_out << "  }\n";
  cls_out << "  void detach_if_aliased_(const std::vector<uint8_t>& dst) const {\n";
  cls_out << "    if (raw_view_.empty() || dst.capacity() == 0) return;\n";
  cls_out << "    const uintptr_t ds = reinterpret_cast<uintptr_t>(dst.data());\n";
  cls_out << "    const uintptr_t de = ds + dst.capacity();\n";
  cls_out << "    const uintptr_t rs = reinterpret_cast<uintptr_t>(raw_view_.data());\n";
  cls_out << "    const uintptr_t re = rs + raw_view_.size();\n";
  cls_out << "    if (ds < re && rs < de) {\n";
  cls_out << "      backing_ = std::make_shared<const std::vector<uint8_t>>(raw_view_.begin(), raw_view_.end());\n";
  cls_out << "      raw_view_ = *backing_;\n";
  cls_out << "    }\n";
  cls_out << "  }\n";
  cls_out << "  ::omnibuf::OpaqueArena& ensure_arena() const {\n";
  cls_out << "    if (!arena_) arena_ = std::make_shared<::omnibuf::OpaqueArena>();\n";
  cls_out << "    return *arena_;\n";
  cls_out << "  }\n";
  cls_out << "  [[nodiscard]] uint8_t ensure_dir_() const {\n";
  if (num_fields > 0) {
    cls_out << "    if (dir_state_ == 0u) {\n";
    if (num_fields > 64) {
      cls_out << "      dir_offsets_.resize(" << num_fields << "u);\n";
    }
    cls_out << "      dir_state_ = ::omnibuf::build_opaque_offset_dir(\n";
    cls_out << "          raw(), kDirSpecs_, dir_present_, dir_offsets_, &field_num_to_ordinal_);\n";
    cls_out << "    }\n";
    cls_out << "    return dir_state_;\n";
  } else {
    cls_out << "    return 4u;\n";
  }
  cls_out << "  }\n";
  cls_out << "  [[nodiscard]] bool dir_has_(size_t ord) const noexcept {\n";
  cls_out << "    return ((dir_present_[ord >> 6] >> (ord & 63u)) & 1u) != 0;\n";
  cls_out << "  }\n\n";

  cls_out << "  struct DirtyScalars {\n";
  for (size_t idx = 0; idx < msg.fields.size(); ++idx) {
    if (is_heap_dirty_field(idx)) continue;
    const auto& f = msg.fields[idx];
    cls_out << "    " << scalar_cpp_type(f, catalog) << " " << dirty_var_name(f) << " = "
            << scalar_default_literal(f, catalog) << ";\n";
  }
  for (const auto& ro : plan.real_oneofs) {
    cls_out << "    uint32_t oneof_" << ro.oneof_index << "_active_ = 0u;\n";
  }
  cls_out << "  };\n\n";

  cls_out << "  struct DirtyHeap {\n";
  for (size_t idx = 0; idx < msg.fields.size(); ++idx) {
    if (!is_heap_dirty_field(idx)) continue;
    const auto& f = msg.fields[idx];
    const std::string dirty_var = dirty_var_name(f);
    const bool is_repeated = (f.label == FieldLabel::Repeated);
    const bool is_opt_scalar = is_explicit_optional_scalar(f, rec.is_proto2);
    if (f.type == FieldType::Message) {
      const std::string target = trim_leading_dot(f.type_name);
      auto map_it = catalog.map_entries.find(target);
      if (map_it != catalog.map_entries.end()) {
        cls_out << "    " << map_cpp_type(map_it->second, catalog) << " " << dirty_var << "{};\n";
      } else if (is_repeated) {
        cls_out << "    std::vector<" << resolve_cpp_message(f.type_name, catalog) << "> "
                << dirty_var << "{};\n";
      } else if (plan.field_uses_box[idx]) {
        cls_out << "    ::omnibuf::Box<" << resolve_cpp_message(f.type_name, catalog) << "> "
                << dirty_var << "{};\n";
        cls_out << "    std::shared_ptr<const std::vector<uint8_t>> " << dirty_cache_var_name(f)
                << "{};\n";
      } else {
        cls_out << "    std::optional<" << resolve_cpp_message(f.type_name, catalog) << "> "
                << dirty_var << "{};\n";
        cls_out << "    std::shared_ptr<const std::vector<uint8_t>> " << dirty_cache_var_name(f)
                << "{};\n";
      }
    } else if (is_repeated) {
      cls_out << "    std::vector<" << scalar_cpp_type(f, catalog) << "> " << dirty_var << "{};\n";
    } else if (is_opt_scalar) {
      cls_out << "    std::optional<" << scalar_cpp_type(f, catalog) << "> " << dirty_var
              << "{};\n";
    } else {
      cls_out << "    " << scalar_cpp_type(f, catalog) << " " << dirty_var << "{};\n";
    }
  }
  cls_out << "  };\n\n";

  cls_out << "  DirtyHeap& ensure_dirty_heap() {\n";
  cls_out << "    if (!dirty_heap_) {\n";
  cls_out << "      dirty_heap_ = std::make_unique<DirtyHeap>();\n";
  cls_out << "    }\n";
  cls_out << "    return *dirty_heap_;\n";
  cls_out << "  }\n";
  cls_out << "  OMNIBUF_NOINLINE void destroy_dirty_heap_() noexcept { dirty_heap_.reset(); }\n\n";

  cls_out << "  mutable std::span<const uint8_t> raw_view_{};\n";
  cls_out << "  mutable std::shared_ptr<const std::vector<uint8_t>> backing_{};\n";
  cls_out << "  mutable std::shared_ptr<::omnibuf::OpaqueArena> arena_{};\n";
  cls_out << "  std::array<uint64_t, " << dirty_words << "> dirty_{};\n";
  cls_out << "  DirtyScalars dirty_scalars_{};\n";
  cls_out << "  std::unique_ptr<DirtyHeap> dirty_heap_{};\n";
  cls_out << "  mutable uint8_t dir_state_ = 0u;\n";
  cls_out << "  mutable std::array<uint64_t, " << dirty_words << "> dir_present_;\n";
  if (num_fields > 0 && num_fields <= 64) {
    cls_out << "  mutable std::array<uint32_t, " << num_fields << "> dir_offsets_;\n";
  } else if (num_fields > 64) {
    cls_out << "  mutable std::vector<uint32_t> dir_offsets_{};\n";
  }
  cls_out << "};\n\n";
}

void emit_view_struct(std::ostringstream& cls_out,
                      std::ostringstream& out_of_line_out,
                      const MessagePlan& plan,
                      const TypeCatalog& catalog) {
  const MessageRecord& rec = *plan.rec;
  const DescriptorProto& msg = *rec.desc;
  const std::string& cls = rec.view_ident;

  cls_out << "struct " << cls << " {\n";
  cls_out << "  constexpr " << cls << "() noexcept = default;\n";
  cls_out << "  constexpr explicit " << cls << "(std::span<const uint8_t> raw) noexcept : raw_(raw) {}\n\n";
  cls_out << "  [[nodiscard]] constexpr std::span<const uint8_t> raw() const noexcept { return raw_; }\n";
  cls_out << "  [[nodiscard]] constexpr bool empty() const noexcept { return raw_.empty(); }\n";
  cls_out << "  [[nodiscard]] ::omnibuf::Result<void> validate(::omnibuf::DecodeOptions opts = {}) const {\n";
  cls_out << "    if (raw_.size() > opts.max_message_bytes) {\n";
  cls_out << "      return ::omnibuf::Error{\"omnibuf: message exceeds max_message_bytes\"};\n";
  cls_out << "    }\n";
  cls_out << "    ::omnibuf::DecodeState state{opts, 0};\n";
  cls_out << "    return ::omnibuf::validate_message_bytes(raw_, 0, state);\n";
  cls_out << "  }\n\n";

  for (size_t idx = 0; idx < msg.fields.size(); ++idx) {
    const auto& f = msg.fields[idx];
    const uint32_t fnum = f.number;
    const bool is_repeated = (f.label == FieldLabel::Repeated);
    const bool is_opt_scalar = is_explicit_optional_scalar(f, rec.is_proto2);
    const bool is_oneof = is_real_oneof_field(f);
    const std::string oneof_group_ref =
        is_oneof ? ("kOneofGroup_" + std::to_string(plan.oneof_idx_to_plan.at(*f.oneof_index)) + "_")
                 : "";

    if (f.type == FieldType::Message) {
      const std::string target = trim_leading_dot(f.type_name);
      auto map_it = catalog.map_entries.find(target);
      if (map_it != catalog.map_entries.end()) {
        const auto& mi = map_it->second;
        const std::string k_cpp = scalar_cpp_type_for_kind(mi.key_type, "", catalog);
        const std::string k_param =
            (mi.key_type == FieldType::String) ? "std::string_view" : k_cpp;
        if (mi.val_type == FieldType::Message) {
          const std::string v_view = resolve_cpp_view(mi.val_type_name, catalog);
          cls_out << "  [[nodiscard]] std::pair<" << v_view << ", bool> lookup_" << f.name << "("
                  << k_param << " key) const;\n";
          out_of_line_out << "inline std::pair<" << v_view << ", bool> " << cls << "::lookup_"
                          << f.name << "(" << k_param << " key) const {\n";
          out_of_line_out << "  const auto [sl, ok] = ::omnibuf::lookup_submsg_map_slice<"
                          << wire_const_expr(mi.key_type) << ", " << k_cpp << ">(raw_, " << fnum
                          << "u, key);\n";
          out_of_line_out << "  return ok ? std::pair<" << v_view << ", bool>{" << v_view
                          << "(sl), true} : std::pair<" << v_view << ", bool>{" << v_view
                          << "{}, false};\n";
          out_of_line_out << "}\n\n";
        } else {
          const std::string v_cpp =
              scalar_cpp_type_for_kind(mi.val_type, mi.val_type_name, catalog);
          cls_out << "  [[nodiscard]] std::pair<" << v_cpp << ", bool> lookup_" << f.name << "("
                  << k_param << " key) const {\n";
          cls_out << "    return ::omnibuf::lookup_scalar_map<" << wire_const_expr(mi.key_type)
                  << ", " << wire_const_expr(mi.val_type) << ", " << k_cpp << ", " << v_cpp
                  << ">(raw_, " << fnum << "u, key);\n";
          cls_out << "  }\n";
        }
        continue;
      }

      const std::string sub_view = resolve_cpp_view(f.type_name, catalog);
      if (is_repeated) {
        cls_out << "  [[nodiscard]] size_t " << f.name << "_len() const noexcept {\n";
        cls_out << "    return ::omnibuf::submsg_arr_len(raw_, " << fnum << "u);\n";
        cls_out << "  }\n";
        cls_out << "  [[nodiscard]] " << sub_view << " get_" << f.name
                << "(size_t idx) const;\n";
        out_of_line_out << "inline " << sub_view << " " << cls << "::get_" << f.name
                        << "(size_t idx) const {\n";
        out_of_line_out << "  const auto [elem, ok] = ::omnibuf::read_submsg_arr_elem(raw_, "
                        << fnum << "u, idx);\n";
        out_of_line_out << "  return ok ? " << sub_view << "(elem) : " << sub_view << "{};\n";
        out_of_line_out << "}\n\n";
        continue;
      }

      cls_out << "  [[nodiscard]] " << sub_view << " get_" << f.name << "() const;\n";
      cls_out << "  [[nodiscard]] ::omnibuf::Result<std::optional<" << sub_view << ">> try_get_"
              << f.name << "() const;\n";
      out_of_line_out << "inline " << sub_view << " " << cls << "::get_" << f.name
                      << "() const {\n";
      if (is_oneof) {
        out_of_line_out << "  const auto [sl, ok] = ::omnibuf::locate_last_oneof_submsg_slice(raw_, "
                        << fnum << "u, " << oneof_group_ref << ");\n";
      } else {
        out_of_line_out << "  const auto [sl, ok] = ::omnibuf::locate_last_submsg_slice(raw_, "
                        << fnum << "u);\n";
      }
      out_of_line_out << "  return ok ? " << sub_view << "(sl) : " << sub_view << "{};\n";
      out_of_line_out << "}\n\n";

      out_of_line_out << "inline ::omnibuf::Result<std::optional<" << sub_view << ">> " << cls
                      << "::try_get_" << f.name << "() const {\n";
      if (is_oneof) {
        out_of_line_out << "  auto r = ::omnibuf::try_locate_last_oneof_submsg_slice(raw_, " << fnum
                        << "u, " << oneof_group_ref << ");\n";
      } else {
        out_of_line_out << "  auto r = ::omnibuf::try_locate_last_submsg_slice(raw_, " << fnum
                        << "u);\n";
      }
      out_of_line_out << "  if (!r) return ::omnibuf::Error{r.error()};\n";
      out_of_line_out << "  if (!r.value().has_value()) return std::optional<" << sub_view
                      << ">{std::nullopt};\n";
      out_of_line_out << "  return std::optional<" << sub_view << ">{" << sub_view
                      << "(*r.value())};\n";
      out_of_line_out << "}\n\n";
      continue;
    }

    if (is_repeated) {
      const uint8_t elem_wt = scalar_wire_const(f.type);
      cls_out << "  [[nodiscard]] size_t " << f.name << "_len() const noexcept {\n";
      cls_out << "    return ::omnibuf::counted_arr_len(raw_, " << fnum << "u, "
              << static_cast<uint32_t>(elem_wt) << "u);\n";
      cls_out << "  }\n";
      continue;
    }

    const std::string fn_prefix = is_oneof ? "::omnibuf::read_oneof_" : "::omnibuf::read_";
    const std::string try_prefix = is_oneof ? "::omnibuf::try_read_oneof_" : "::omnibuf::try_read_";
    const std::string extra_arg = is_oneof ? (", " + oneof_group_ref) : "";
    const std::string def_fn = default_fn_name(f);
    const std::string def_view_fn = default_view_fn_name(f);
    emit_delegating_default_helpers(cls_out, f, rec, catalog, "  ");

    if (f.type == FieldType::String) {
      if (is_opt_scalar) {
        cls_out << "  [[nodiscard]] std::optional<std::string_view> get_" << f.name
                << "() const {\n";
        cls_out << "    const auto [sv, ok] = " << fn_prefix << "string_view(raw_, " << fnum << "u"
                << extra_arg << ");\n";
        cls_out << "    return ok ? std::optional<std::string_view>{sv} : std::nullopt;\n";
        cls_out << "  }\n";
        cls_out << "  [[nodiscard]] ::omnibuf::Result<std::optional<std::string_view>> try_get_"
                << f.name << "() const {\n";
        cls_out << "    return " << try_prefix << "string_view(raw_, " << fnum << "u" << extra_arg
                << ");\n";
        cls_out << "  }\n";
        cls_out << "  [[nodiscard]] std::string_view "
                << safe_join_ident(safe_join_ident("get_", f.name), "_or_default")
                << "() const {\n";
        cls_out << "    const auto [sv, ok] = " << fn_prefix << "string_view(raw_, " << fnum << "u"
                << extra_arg << ");\n";
        cls_out << "    return ok ? sv : " << def_view_fn << "();\n";
        cls_out << "  }\n";
        cls_out << "  [[nodiscard]] ::omnibuf::Result<std::string_view> "
                << safe_join_ident(safe_join_ident("try_get_", f.name), "_or_default")
                << "() const {\n";
        cls_out << "    auto r = " << try_prefix << "string_view(raw_, " << fnum << "u" << extra_arg
                << ");\n";
        cls_out << "    if (!r) return ::omnibuf::Error{r.error()};\n";
        cls_out << "    return r.value().value_or(" << def_view_fn << "());\n";
        cls_out << "  }\n";
      } else {
        cls_out << "  [[nodiscard]] std::string_view get_" << f.name << "() const {\n";
        cls_out << "    const auto [sv, ok] = " << fn_prefix << "string_view(raw_, " << fnum << "u"
                << extra_arg << ");\n";
        cls_out << "    return ok ? sv : " << def_view_fn << "();\n";
        cls_out << "  }\n";
        cls_out << "  [[nodiscard]] ::omnibuf::Result<std::string_view> try_get_" << f.name
                << "() const {\n";
        cls_out << "    auto r = " << try_prefix << "string_view(raw_, " << fnum << "u" << extra_arg
                << ");\n";
        cls_out << "    if (!r) return ::omnibuf::Error{r.error()};\n";
        cls_out << "    return r.value().value_or(" << def_view_fn << "());\n";
        cls_out << "  }\n";
      }
      continue;
    }

    if (f.type == FieldType::Bytes) {
      if (is_opt_scalar) {
        cls_out << "  [[nodiscard]] std::optional<std::span<const uint8_t>> get_" << f.name
                << "() const {\n";
        cls_out << "    const auto [sp, ok] = " << fn_prefix << "bytes_view(raw_, " << fnum << "u"
                << extra_arg << ");\n";
        cls_out << "    return ok ? std::optional<std::span<const uint8_t>>{sp} : std::nullopt;\n";
        cls_out << "  }\n";
        cls_out << "  [[nodiscard]] ::omnibuf::Result<std::optional<std::span<const uint8_t>>> try_get_"
                << f.name << "() const {\n";
        cls_out << "    return " << try_prefix << "bytes_view(raw_, " << fnum << "u" << extra_arg
                << ");\n";
        cls_out << "  }\n";
        cls_out << "  [[nodiscard]] std::span<const uint8_t> "
                << safe_join_ident(safe_join_ident("get_", f.name), "_or_default")
                << "() const {\n";
        cls_out << "    const auto [sp, ok] = " << fn_prefix << "bytes_view(raw_, " << fnum << "u"
                << extra_arg << ");\n";
        cls_out << "    return ok ? sp : " << def_view_fn << "();\n";
        cls_out << "  }\n";
        cls_out << "  [[nodiscard]] ::omnibuf::Result<std::span<const uint8_t>> "
                << safe_join_ident(safe_join_ident("try_get_", f.name), "_or_default")
                << "() const {\n";
        cls_out << "    auto r = " << try_prefix << "bytes_view(raw_, " << fnum << "u" << extra_arg
                << ");\n";
        cls_out << "    if (!r) return ::omnibuf::Error{r.error()};\n";
        cls_out << "    return r.value().value_or(" << def_view_fn << "());\n";
        cls_out << "  }\n";
      } else {
        cls_out << "  [[nodiscard]] std::span<const uint8_t> get_" << f.name
                << "() const {\n";
        cls_out << "    const auto [sp, ok] = " << fn_prefix << "bytes_view(raw_, " << fnum << "u"
                << extra_arg << ");\n";
        cls_out << "    return ok ? sp : " << def_view_fn << "();\n";
        cls_out << "  }\n";
        cls_out << "  [[nodiscard]] ::omnibuf::Result<std::span<const uint8_t>> try_get_" << f.name
                << "() const {\n";
        cls_out << "    auto r = " << try_prefix << "bytes_view(raw_, " << fnum << "u" << extra_arg
                << ");\n";
        cls_out << "    if (!r) return ::omnibuf::Error{r.error()};\n";
        cls_out << "    return r.value().value_or(" << def_view_fn << "());\n";
        cls_out << "  }\n";
      }
      continue;
    }

    const std::string cpp_t = scalar_cpp_type(f, catalog);
    auto read_suffix = [&]() -> std::string_view {
      switch (f.type) {
        case FieldType::Uint32:
        case FieldType::Uint64:
          return "uint";
        case FieldType::Int32:
        case FieldType::Sint32:
        case FieldType::Int64:
        case FieldType::Sint64:
        case FieldType::Enum:
          return "sint";
        case FieldType::Bool:
          return "bool";
        case FieldType::Fixed32:
          return "fixed32";
        case FieldType::Sfixed32:
          return "sfixed32";
        case FieldType::Float:
          return "float32";
        case FieldType::Fixed64:
          return "fixed64";
        case FieldType::Sfixed64:
          return "sfixed64";
        case FieldType::Double:
        default:
          return "float64";
      }
    };
    const std::string_view rsuf = read_suffix();

    if (is_opt_scalar) {
      cls_out << "  [[nodiscard]] std::optional<" << cpp_t << "> get_" << f.name
              << "() const {\n";
      cls_out << "    const auto [v, ok] = " << fn_prefix << rsuf << "(raw_, " << fnum << "u"
              << extra_arg << ");\n";
      if (f.type == FieldType::Enum) {
        cls_out << "    return ok ? std::optional<" << cpp_t << ">{static_cast<" << cpp_t
                << ">(static_cast<int32_t>(v))} : std::nullopt;\n";
      } else {
        cls_out << "    return ok ? std::optional<" << cpp_t << ">{static_cast<" << cpp_t
                << ">(v)} : std::nullopt;\n";
      }
      cls_out << "  }\n";
      cls_out << "  [[nodiscard]] ::omnibuf::Result<std::optional<" << cpp_t << ">> try_get_"
              << f.name << "() const {\n";
      cls_out << "    auto r = " << try_prefix << rsuf << "(raw_, " << fnum << "u" << extra_arg
              << ");\n";
      cls_out << "    if (!r) return ::omnibuf::Error{r.error()};\n";
      cls_out << "    if (!r.value().has_value()) return std::optional<" << cpp_t
              << ">{std::nullopt};\n";
      if (f.type == FieldType::Enum) {
        cls_out << "    return std::optional<" << cpp_t << ">{static_cast<" << cpp_t
                << ">(static_cast<int32_t>(*r.value()))};\n";
      } else {
        cls_out << "    return std::optional<" << cpp_t << ">{static_cast<" << cpp_t
                << ">(*r.value())};\n";
      }
      cls_out << "  }\n";
      cls_out << "  [[nodiscard]] " << cpp_t << " "
              << safe_join_ident(safe_join_ident("get_", f.name), "_or_default") << "() const {\n";
      cls_out << "    const auto v = get_" << f.name << "();\n";
      cls_out << "    return v.has_value() ? *v : " << def_fn << "();\n";
      cls_out << "  }\n";
      cls_out << "  [[nodiscard]] ::omnibuf::Result<" << cpp_t << "> "
              << safe_join_ident(safe_join_ident("try_get_", f.name), "_or_default")
              << "() const {\n";
      cls_out << "    auto r = try_get_" << f.name << "();\n";
      cls_out << "    if (!r) return ::omnibuf::Error{r.error()};\n";
      cls_out << "    return r.value().has_value() ? *r.value() : " << def_fn << "();\n";
      cls_out << "  }\n";
    } else {
      cls_out << "  [[nodiscard]] " << cpp_t << " get_" << f.name << "() const {\n";
      cls_out << "    const auto [v, ok] = " << fn_prefix << rsuf << "(raw_, " << fnum << "u"
              << extra_arg << ");\n";
      if (f.type == FieldType::Enum) {
        cls_out << "    return ok ? static_cast<" << cpp_t << ">(static_cast<int32_t>(v)) : "
                << def_fn << "();\n";
      } else {
        cls_out << "    return ok ? static_cast<" << cpp_t << ">(v) : " << def_fn << "();\n";
      }
      cls_out << "  }\n";
      cls_out << "  [[nodiscard]] ::omnibuf::Result<" << cpp_t << "> try_get_" << f.name
              << "() const {\n";
      cls_out << "    auto r = " << try_prefix << rsuf << "(raw_, " << fnum << "u" << extra_arg
              << ");\n";
      cls_out << "    if (!r) return ::omnibuf::Error{r.error()};\n";
      cls_out << "    if (!r.value().has_value()) return " << def_fn << "();\n";
      if (f.type == FieldType::Enum) {
        cls_out << "    return static_cast<" << cpp_t << ">(static_cast<int32_t>(*r.value()));\n";
      } else {
        cls_out << "    return static_cast<" << cpp_t << ">(*r.value());\n";
      }
      cls_out << "  }\n";
    }
  }

  cls_out << "\n private:\n";
  for (size_t pi = 0; pi < plan.real_oneofs.size(); ++pi) {
    const auto& ro = plan.real_oneofs[pi];
    cls_out << "  static constexpr std::array<::omnibuf::OneofBranchSpec, "
            << ro.field_indices.size() << "> kOneofGroup_" << pi << "_ = {{\n";
    for (size_t fi : ro.field_indices) {
      const auto& f = msg.fields[fi];
      cls_out << "      {" << f.number << "u, " << field_expected_wire_mask(f, catalog) << "u},\n";
    }
    cls_out << "  }};\n";
  }
  cls_out << "  std::span<const uint8_t> raw_{};\n";
  cls_out << "};\n\n";
}

void emit_clear_borrowed_member(std::ostringstream& out,
                                const FieldDescriptorProto& f,
                                std::string_view ident,
                                bool is_optional_scalar,
                                const MessageRecord& rec,
                                const TypeCatalog& catalog,
                                std::string_view indent) {
  const bool is_repeated = (f.label == FieldLabel::Repeated);
  if (f.type == FieldType::Message) {
    const std::string target = trim_leading_dot(f.type_name);
    if (catalog.map_entries.contains(target) || is_repeated) {
      out << indent << ident << ".clear();\n";
    } else {
      out << indent << ident << ".reset();\n";
    }
  } else if (is_optional_scalar) {
    out << indent << ident << ".reset();\n";
  } else if (is_repeated) {
    out << indent << ident << ".clear();\n";
  } else if (f.type == FieldType::String || f.type == FieldType::Bytes) {
    if (has_nonempty_seq_default(f, catalog)) {
      out << indent << ident << " = " << rec.cpp_qualified << "::" << default_view_fn_name(f)
          << "();\n";
    } else {
      out << indent << ident << " = {};\n";
    }
  } else {
    out << indent << ident << " = " << scalar_default_literal(f, catalog) << ";\n";
  }
}

void emit_borrowed_struct(std::ostringstream& out,
                          const MessagePlan& plan,
                          const TypeCatalog& catalog) {
  const MessageRecord& rec = *plan.rec;
  const DescriptorProto& msg = *rec.desc;
  const std::string& cls = rec.borrowed_ident;

  out << "struct " << cls << " {\n";
  for (const auto& ro : plan.real_oneofs) {
    out << "  enum class " << ro.enum_name << " : uint32_t {\n";
    out << "    kNotSet = 0,\n";
    for (size_t fi : ro.field_indices) {
      out << "    k" << to_pascal_case(msg.fields[fi].name) << " = " << msg.fields[fi].number
          << "u,\n";
    }
    out << "  };\n\n";
  }

  for (size_t i = 0; i < msg.fields.size(); ++i) {
    const auto& f = msg.fields[i];
    const std::string& ident = plan.field_idents[i];
    const bool is_repeated = (f.label == FieldLabel::Repeated);
    const bool is_opt_scalar = is_explicit_optional_scalar(f, rec.is_proto2);
    if (f.type == FieldType::Message) {
      const std::string target = trim_leading_dot(f.type_name);
      auto map_it = catalog.map_entries.find(target);
      if (map_it != catalog.map_entries.end()) {
        out << "  " << borrowed_map_cpp_type(map_it->second, catalog) << " " << ident << "{};\n";
      } else if (is_repeated) {
        out << "  std::vector<" << resolve_cpp_borrowed(f.type_name, catalog) << "> " << ident
            << "{};\n";
      } else if (plan.field_uses_box[i]) {
        out << "  ::omnibuf::Box<" << resolve_cpp_borrowed(f.type_name, catalog) << "> " << ident
            << "{};\n";
      } else {
        out << "  std::optional<" << resolve_cpp_borrowed(f.type_name, catalog) << "> " << ident
            << "{};\n";
      }
    } else if (is_repeated) {
      out << "  std::vector<" << borrowed_scalar_cpp_type(f, catalog) << "> " << ident << "{};\n";
    } else if (is_opt_scalar) {
      out << "  std::optional<" << borrowed_scalar_cpp_type(f, catalog) << "> " << ident << "{};\n";
    } else if (f.type == FieldType::String || f.type == FieldType::Bytes) {
      if (has_nonempty_seq_default(f, catalog)) {
        out << "  " << borrowed_scalar_cpp_type(f, catalog) << " " << ident << " = "
            << rec.cpp_qualified << "::" << default_view_fn_name(f) << "();\n";
      } else {
        out << "  " << borrowed_scalar_cpp_type(f, catalog) << " " << ident << "{};\n";
      }
    } else {
      out << "  " << scalar_cpp_type(f, catalog) << " " << ident << " = "
          << scalar_default_literal(f, catalog) << ";\n";
    }
  }
  for (const auto& ro : plan.real_oneofs) {
    out << "  " << ro.enum_name << " " << ro.member_var << " = " << ro.enum_name << "::kNotSet;\n";
  }
  if (!msg.fields.empty() || !plan.real_oneofs.empty()) {
    out << "\n";
  }

  out << "  void clear();\n";
  out << "  [[nodiscard]] ::omnibuf::Result<void> unmarshal_omnibuf(std::span<const uint8_t> data, ::omnibuf::DecodeOptions opts = {});\n";
  out << "  [[nodiscard]] ::omnibuf::Result<void> decode_omnibuf(std::span<const uint8_t> data, int depth, bool merge, bool is_fresh = false, ::omnibuf::DecodeOptions opts = {});\n";
  out << "  template <bool ClearUnseen>\n";
  out << "  [[nodiscard]] const char* decode_omnibuf_impl(std::span<const uint8_t> data, int depth, bool merge, ::omnibuf::DecodeState& state);\n";
  out << "  template <bool ClearUnseen>\n";
  out << "  [[nodiscard]] OMNIBUF_NOINLINE const char* decode_omnibuf_slow_(std::span<const uint8_t> data, int depth, bool merge, size_t pos, uint64_t seen0, ::omnibuf::DecodeState& state);\n";
  out << "  [[nodiscard]] const char* decode_omnibuf_raw(std::span<const uint8_t> data, int depth, bool merge, bool is_fresh, ::omnibuf::DecodeState& state);\n";
  out << "  [[nodiscard]] const char* decode_omnibuf_raw(std::span<const uint8_t> data, int depth, bool merge, bool is_fresh = false);\n";
  out << "};\n\n";
}

void emit_borrowed_methods(std::ostringstream& out,
                           const MessagePlan& plan,
                           const TypeCatalog& catalog) {
  const MessageRecord& rec = *plan.rec;
  const DescriptorProto& msg = *rec.desc;
  const std::string& cls = rec.borrowed_ident;
  const size_t seen_words = std::max<size_t>(1, (msg.fields.size() + 63) / 64);

  out << "inline void " << cls << "::clear() {\n";
  for (size_t i = 0; i < msg.fields.size(); ++i) {
    const auto& f = msg.fields[i];
    emit_clear_borrowed_member(out, f, "this->" + plan.field_idents[i],
                               is_explicit_optional_scalar(f, rec.is_proto2), rec, catalog, "  ");
  }
  for (const auto& ro : plan.real_oneofs) {
    out << "  this->" << ro.member_var << " = " << ro.enum_name << "::kNotSet;\n";
  }
  out << "}\n\n";

  out << "inline ::omnibuf::Result<void> " << cls
      << "::unmarshal_omnibuf(std::span<const uint8_t> data, ::omnibuf::DecodeOptions opts) {\n";
  out << "  if (data.size() > opts.max_message_bytes) [[unlikely]] {\n";
  out << "    return ::omnibuf::Error{\"omnibuf: message exceeds max_message_bytes\"};\n";
  out << "  }\n";
  out << "  ::omnibuf::DecodeState state{opts, 0};\n";
  out << "  const char* err = decode_omnibuf_raw(data, 0, false, false, state);\n";
  out << "  if (err != nullptr) [[unlikely]] return ::omnibuf::Error{err};\n";
  out << "  return ::omnibuf::Result<void>::success();\n";
  out << "}\n\n";

  out << "inline ::omnibuf::Result<void> " << cls
      << "::decode_omnibuf(std::span<const uint8_t> data, int depth, bool merge, bool is_fresh, ::omnibuf::DecodeOptions opts) {\n";
  out << "  if (data.size() > opts.max_message_bytes) [[unlikely]] {\n";
  out << "    return ::omnibuf::Error{\"omnibuf: message exceeds max_message_bytes\"};\n";
  out << "  }\n";
  out << "  ::omnibuf::DecodeState state{opts, 0};\n";
  out << "  const char* err = decode_omnibuf_raw(data, depth, merge, is_fresh, state);\n";
  out << "  if (err != nullptr) [[unlikely]] return ::omnibuf::Error{err};\n";
  out << "  return ::omnibuf::Result<void>::success();\n";
  out << "}\n\n";

  out << "inline const char* " << cls
      << "::decode_omnibuf_raw(std::span<const uint8_t> data, int depth, bool merge, bool is_fresh) {\n";
  out << "  ::omnibuf::DecodeState state{};\n";
  out << "  return decode_omnibuf_raw(data, depth, merge, is_fresh, state);\n";
  out << "}\n\n";

  out << "inline const char* " << cls
      << "::decode_omnibuf_raw(std::span<const uint8_t> data, int depth, bool merge, bool is_fresh, ::omnibuf::DecodeState& state) {\n";
  out << "  if (!merge && !is_fresh) {\n";
  out << "    return decode_omnibuf_impl<true>(data, depth, merge, state);\n";
  out << "  }\n";
  out << "  return decode_omnibuf_impl<false>(data, depth, merge, state);\n";
  out << "}\n\n";

  // Check if message qualifies for the canonical ascending-tag straight-line fast path.
  bool can_fast_path = !msg.fields.empty() && plan.real_oneofs.empty() && msg.fields.size() <= 16;
  if (can_fast_path) {
    uint32_t prev_fnum = 0;
    for (size_t idx = 0; idx < msg.fields.size(); ++idx) {
      const auto& f = msg.fields[idx];
      if (f.number <= prev_fnum || f.number > 1023u ||
          is_explicit_optional_scalar(f, rec.is_proto2)) {
        can_fast_path = false;
        break;
      }
      if (f.type == FieldType::Message &&
          catalog.map_entries.contains(trim_leading_dot(f.type_name))) {
        can_fast_path = false;
        break;
      }
      prev_fnum = f.number;
    }
  }

  out << "template <bool ClearUnseen>\n";
  out << ((can_fast_path && msg.fields.size() <= 8) ? "OMNIBUF_ALWAYS_INLINE inline const char* "
                                                    : "inline const char* ")
      << cls
      << "::decode_omnibuf_impl(std::span<const uint8_t> data, int depth, bool merge, ::omnibuf::DecodeState& state) {\n";
  out << "  if (depth > state.opts.max_depth) [[unlikely]] {\n";
  out << "    return \"omnibuf: max nesting depth exceeded\";\n";
  out << "  }\n";

  if (can_fast_path) {
    out << "  if (!merge) [[likely]] {\n";
    out << "    const size_t n = data.size();\n";
    out << "    const uint8_t* base = data.data();\n";
    out << "    size_t pos = 0;\n";
    for (size_t idx = 0; idx < msg.fields.size(); ++idx) {
      const auto& f = msg.fields[idx];
      const std::string ident = "this->" + plan.field_idents[idx];
      const uint64_t fnum = f.number;
      const bool is_repeated = (f.label == FieldLabel::Repeated);
      const uint64_t seen_before = (idx == 0) ? 0ULL : ((uint64_t{1} << idx) - 1u);

      auto emit_tag_check = [&](uint64_t expected_tag) {
        if (expected_tag <= 127u) {
          const uint8_t enc = static_cast<uint8_t>((expected_tag << 1) | 1u);
          out << "    if (pos >= n || base[pos] != " << static_cast<unsigned>(enc)
              << "u) [[unlikely]] return decode_omnibuf_slow_<ClearUnseen>(data, depth, merge, pos, "
              << seen_before << "ULL, state);\n";
          out << "    ++pos;\n";
        } else {
          const uint16_t enc = static_cast<uint16_t>((expected_tag << 2) | 2u);
          out << "    if (n - pos < 2 || ::omnibuf::read_u16_le(base + pos) != "
              << static_cast<unsigned>(enc)
              << "u) [[unlikely]] return decode_omnibuf_slow_<ClearUnseen>(data, depth, merge, pos, "
              << seen_before << "ULL, state);\n";
          out << "    pos += 2;\n";
        }
      };

      if (f.type == FieldType::Bool && !is_repeated) {
        const uint64_t tf = (fnum << 4) | omnibuf::WireBoolFalse;
        const uint64_t tt = (fnum << 4) | omnibuf::WireBoolTrue;
        if (tt <= 127u) {
          const uint8_t ef = static_cast<uint8_t>((tf << 1) | 1u);
          const uint8_t et = static_cast<uint8_t>((tt << 1) | 1u);
          out << "    if (pos >= n || (base[pos] != " << static_cast<unsigned>(ef)
              << "u && base[pos] != " << static_cast<unsigned>(et)
              << "u)) [[unlikely]] return decode_omnibuf_slow_<ClearUnseen>(data, depth, merge, pos, "
              << seen_before << "ULL, state);\n";
          out << "    " << ident << " = (base[pos++] == " << static_cast<unsigned>(et) << "u);\n";
        } else {
          const uint16_t ef = static_cast<uint16_t>((tf << 2) | 2u);
          const uint16_t et = static_cast<uint16_t>((tt << 2) | 2u);
          out << "    if (n - pos < 2) [[unlikely]] return decode_omnibuf_slow_<ClearUnseen>(data, depth, merge, pos, "
              << seen_before << "ULL, state);\n";
          out << "    {\n";
          out << "      const uint16_t tv = ::omnibuf::read_u16_le(base + pos);\n";
          out << "      if (tv != " << static_cast<unsigned>(ef) << "u && tv != "
              << static_cast<unsigned>(et)
              << "u) [[unlikely]] return decode_omnibuf_slow_<ClearUnseen>(data, depth, merge, pos, "
              << seen_before << "ULL, state);\n";
          out << "      " << ident << " = (tv == " << static_cast<unsigned>(et) << "u);\n";
          out << "      pos += 2;\n";
          out << "    }\n";
        }
        continue;
      }

      if (f.type == FieldType::Message) {
        if (is_repeated) {
          emit_tag_check((fnum << 4) | omnibuf::WireArray);
          out << "    {\n";
          out << "      if (depth + 1 > state.opts.max_depth) [[unlikely]] return \"omnibuf: max nesting depth exceeded\";\n";
          out << "      const auto ar = ::omnibuf::read_len_slice_fast(data, pos, 2);\n";
          out << "      if (!ar) [[unlikely]] return ar.err;\n";
          out << "      const auto body = ar.span();\n";
          out << "      const auto hdr = ::omnibuf::parse_array_header(body);\n";
          out << "      if (!hdr.ok || hdr.elem_wt != ::omnibuf::WireSubMsg) [[unlikely]] return \"omnibuf: invalid submsg array header\";\n";
          out << "      if (!state.charge_elements(hdr.count)) [[unlikely]] return \"omnibuf: max decoded elements exceeded\";\n";
          out << "      size_t p = hdr.pos;\n";
          out << "      if (hdr.count <= 64u) [[likely]] {\n";
          out << "        const size_t existing_sz = " << ident << ".size();\n";
          out << "        const size_t reuse_n = std::min(existing_sz, hdr.count);\n";
          out << "        if (hdr.count != existing_sz) " << ident << ".resize(hdr.count);\n";
          out << "        auto* out_elems = " << ident << ".data();\n";
          out << "        for (size_t i = 0; i < reuse_n; ++i) {\n";
          out << "          const auto es = ::omnibuf::read_len_slice_fast(body, p, 0);\n";
          out << "          if (!es) [[unlikely]] return es.err;\n";
          out << "          const char* dr = out_elems[i].template decode_omnibuf_impl<true>(es.span(), depth + 2, false, state);\n";
          out << "          if (dr != nullptr) [[unlikely]] return dr;\n";
          out << "          p = es.next_pos;\n";
          out << "        }\n";
          out << "        for (size_t i = reuse_n; i < hdr.count; ++i) {\n";
          out << "          const auto es = ::omnibuf::read_len_slice_fast(body, p, 0);\n";
          out << "          if (!es) [[unlikely]] return es.err;\n";
          out << "          const char* dr = out_elems[i].template decode_omnibuf_impl<false>(es.span(), depth + 2, false, state);\n";
          out << "          if (dr != nullptr) [[unlikely]] return dr;\n";
          out << "          p = es.next_pos;\n";
          out << "        }\n";
          out << "      } else {\n";
          out << "        " << ident << ".clear();\n";
          out << "        " << ident << ".reserve(::omnibuf::bounded_reserve_target(" << ident
              << ".capacity(), 0u, hdr.count));\n";
          out << "        for (size_t i = 0; i < hdr.count; ++i) {\n";
          out << "          const auto es = ::omnibuf::read_len_slice_fast(body, p, 0);\n";
          out << "          if (!es) [[unlikely]] return es.err;\n";
          out << "          auto& elem = " << ident << ".emplace_back();\n";
          out << "          const char* dr = elem.template decode_omnibuf_impl<false>(es.span(), depth + 2, false, state);\n";
          out << "          if (dr != nullptr) [[unlikely]] return dr;\n";
          out << "          p = es.next_pos;\n";
          out << "        }\n";
          out << "      }\n";
          out << "      if (p != body.size()) [[unlikely]] return \"omnibuf: trailing bytes in submsg array\";\n";
          out << "      pos = ar.next_pos;\n";
          out << "    }\n";
        } else {
          emit_tag_check((fnum << 4) | omnibuf::WireSubMsg);
          out << "    {\n";
          out << "      const auto sr = ::omnibuf::read_len_slice_fast(data, pos, 0);\n";
          out << "      if (!sr) [[unlikely]] return sr.err;\n";
          out << "      const char* dr = nullptr;\n";
          out << "      if (!" << ident << ".has_value()) {\n";
          out << "        " << ident << ".emplace();\n";
          out << "        dr = " << ident
              << "->template decode_omnibuf_impl<false>(sr.span(), depth + 1, false, state);\n";
          out << "      } else {\n";
          out << "        dr = " << ident
              << "->template decode_omnibuf_impl<true>(sr.span(), depth + 1, false, state);\n";
          out << "      }\n";
          out << "      if (dr != nullptr) [[unlikely]] return dr;\n";
          out << "      pos = sr.next_pos;\n";
          out << "    }\n";
        }
        continue;
      }

      if (is_repeated) {
        emit_tag_check((fnum << 4) | omnibuf::WireArray);
        out << "    {\n";
        out << "      if (depth + 1 > state.opts.max_depth) [[unlikely]] return \"omnibuf: max nesting depth exceeded\";\n";
        out << "      const auto ar = ::omnibuf::read_len_slice_fast(data, pos, 2);\n";
        out << "      if (!ar) [[unlikely]] return ar.err;\n";
        switch (f.type) {
          case FieldType::String:
            out << "      if (!::omnibuf::assign_string_view_arr_body(" << ident
                << ", ar.span(), &state)) [[unlikely]] return \"omnibuf: invalid string array\";\n";
            break;
          case FieldType::Bytes:
            out << "      if (!::omnibuf::assign_bytes_view_arr_body(" << ident
                << ", ar.span(), &state)) [[unlikely]] return \"omnibuf: invalid bytes array\";\n";
            break;
          case FieldType::Bool:
            out << "      " << ident << ".clear();\n";
            out << "      if (!::omnibuf::append_bool_arr_body(" << ident
                << ", ar.span(), &state)) [[unlikely]] return \"omnibuf: invalid bool array\";\n";
            break;
          case FieldType::Uint32:
          case FieldType::Uint64:
            out << "      if (!::omnibuf::assign_uint_arr_body(" << ident
                << ", ar.span(), &state)) [[unlikely]] return \"omnibuf: invalid uint array\";\n";
            break;
          case FieldType::Int32:
          case FieldType::Sint32:
          case FieldType::Int64:
          case FieldType::Sint64:
          case FieldType::Enum:
            out << "      if (!::omnibuf::assign_sint_arr_body(" << ident
                << ", ar.span(), &state)) [[unlikely]] return \"omnibuf: invalid sint array\";\n";
            break;
          case FieldType::Fixed32:
            out << "      " << ident << ".clear();\n";
            out << "      if (!::omnibuf::append_fixed32_arr_body(" << ident
                << ", ar.span(), ::omnibuf::WireFixed32, &state)) [[unlikely]] return \"omnibuf: invalid fixed32 array\";\n";
            break;
          case FieldType::Sfixed32:
            out << "      " << ident << ".clear();\n";
            out << "      if (!::omnibuf::append_fixed32_arr_body(" << ident
                << ", ar.span(), ::omnibuf::WireSfixed32, &state)) [[unlikely]] return \"omnibuf: invalid sfixed32 array\";\n";
            break;
          case FieldType::Float:
            out << "      " << ident << ".clear();\n";
            out << "      if (!::omnibuf::append_fixed32_arr_body(" << ident
                << ", ar.span(), ::omnibuf::WireFloat32, &state)) [[unlikely]] return \"omnibuf: invalid float32 array\";\n";
            break;
          case FieldType::Fixed64:
            out << "      " << ident << ".clear();\n";
            out << "      if (!::omnibuf::append_fixed64_arr_body(" << ident
                << ", ar.span(), ::omnibuf::WireFixed64, &state)) [[unlikely]] return \"omnibuf: invalid fixed64 array\";\n";
            break;
          case FieldType::Sfixed64:
            out << "      " << ident << ".clear();\n";
            out << "      if (!::omnibuf::append_fixed64_arr_body(" << ident
                << ", ar.span(), ::omnibuf::WireSfixed64, &state)) [[unlikely]] return \"omnibuf: invalid sfixed64 array\";\n";
            break;
          case FieldType::Double:
            out << "      " << ident << ".clear();\n";
            out << "      if (!::omnibuf::append_fixed64_arr_body(" << ident
                << ", ar.span(), ::omnibuf::WireFloat64, &state)) [[unlikely]] return \"omnibuf: invalid float64 array\";\n";
            break;
          default:
            break;
        }
        out << "      pos = ar.next_pos;\n";
        out << "    }\n";
        continue;
      }

      const uint8_t wt = scalar_wire_const(f.type);
      emit_tag_check((fnum << 4) | wt);
      const std::string cpp_t = scalar_cpp_type(f, catalog);
      switch (f.type) {
        case FieldType::Uint32:
        case FieldType::Uint64:
          out << "    {\n";
          out << "      uint64_t v = 0;\n";
          out << "      if (!::omnibuf::read_varint_fast(base, n, pos, v)) [[unlikely]] return \"omnibuf: truncated uint\";\n";
          out << "      " << ident << " = static_cast<" << cpp_t << ">(v);\n";
          out << "    }\n";
          break;
        case FieldType::Int32:
        case FieldType::Sint32:
        case FieldType::Int64:
        case FieldType::Sint64:
        case FieldType::Enum:
          out << "    {\n";
          out << "      uint64_t v = 0;\n";
          out << "      if (!::omnibuf::read_varint_fast(base, n, pos, v)) [[unlikely]] return \"omnibuf: truncated sint\";\n";
          if (f.type == FieldType::Enum) {
            out << "      " << ident << " = static_cast<" << cpp_t
                << ">(static_cast<int32_t>(::omnibuf::decode_zigzag(v)));\n";
          } else {
            out << "      " << ident << " = static_cast<" << cpp_t
                << ">(::omnibuf::decode_zigzag(v));\n";
          }
          out << "    }\n";
          break;
        case FieldType::Fixed32:
        case FieldType::Sfixed32:
        case FieldType::Float:
          out << "    if (n - pos < 4) [[unlikely]] return \"omnibuf: truncated 32-bit scalar\";\n";
          if (f.type == FieldType::Float) {
            out << "    " << ident
                << " = ::omnibuf::bits_to_float32(::omnibuf::read_u32_le(base + pos));\n";
          } else {
            out << "    " << ident << " = static_cast<" << cpp_t
                << ">(::omnibuf::read_u32_le(base + pos));\n";
          }
          out << "    pos += 4;\n";
          break;
        case FieldType::Fixed64:
        case FieldType::Sfixed64:
        case FieldType::Double:
          out << "    if (n - pos < 8) [[unlikely]] return \"omnibuf: truncated 64-bit scalar\";\n";
          if (f.type == FieldType::Double) {
            out << "    " << ident
                << " = ::omnibuf::bits_to_float64(::omnibuf::read_u64_le(base + pos));\n";
          } else {
            out << "    " << ident << " = static_cast<" << cpp_t
                << ">(::omnibuf::read_u64_le(base + pos));\n";
          }
          out << "    pos += 8;\n";
          break;
        case FieldType::String:
          out << "    {\n";
          out << "      const auto sr = ::omnibuf::read_str_slice_fast(data, pos);\n";
          out << "      if (!sr) [[unlikely]] return sr.err;\n";
          out << "      " << ident
              << " = std::string_view(reinterpret_cast<const char*>(sr.ptr), sr.len);\n";
          out << "      pos = sr.next_pos;\n";
          out << "    }\n";
          break;
        case FieldType::Bytes:
          out << "    {\n";
          out << "      const auto br = ::omnibuf::read_len_slice_fast(data, pos, 0);\n";
          out << "      if (!br) [[unlikely]] return br.err;\n";
          out << "      " << ident << " = br.span();\n";
          out << "      pos = br.next_pos;\n";
          out << "    }\n";
          break;
        default:
          break;
      }
    }
    out << "    if (pos == n) [[likely]] return nullptr;\n";
    out << "    return decode_omnibuf_slow_<ClearUnseen>(data, depth, merge, pos, "
        << ((uint64_t{1} << msg.fields.size()) - 1u) << "ULL, state);\n";
    out << "  }\n";
  }
  out << "  return decode_omnibuf_slow_<ClearUnseen>(data, depth, merge, 0u, 0ULL, state);\n";
  out << "}\n\n";

  out << "template <bool ClearUnseen>\n";
  out << "OMNIBUF_NOINLINE inline const char* " << cls
      << "::decode_omnibuf_slow_(std::span<const uint8_t> data, int depth, bool merge, size_t pos, uint64_t seen0, ::omnibuf::DecodeState& state) {\n";
  out << "  (void)merge;\n";
  out << "  std::array<uint64_t, " << seen_words << "> seen_words{};\n";
  out << "  seen_words[0] = seen0;\n";
  out << "  (void)seen_words;\n";
  out << "  const size_t n = data.size();\n";
  out << "  const uint8_t* base = data.data();\n";

  out << "  while (pos < n) {\n";
  out << "    uint64_t tag = 0;\n";
  out << "    const uint8_t b0 = base[pos];\n";
  out << "    if ((b0 & 1u) != 0) [[likely]] {\n";
  out << "      tag = static_cast<uint64_t>(b0 >> 1);\n";
  out << "      ++pos;\n";
  out << "    } else if ((b0 & 2u) != 0 && pos + 2 <= n) {\n";
  out << "      tag = static_cast<uint64_t>(::omnibuf::read_u16_le(base + pos) >> 2);\n";
  out << "      pos += 2;\n";
  out << "    } else {\n";
  out << "      const auto [t64, tn] = ::omnibuf::decode_varint(data.subspan(pos));\n";
  out << "      if (tn == 0 || (t64 >> 4) > ::omnibuf::MAX_FIELD_NUMBER) [[unlikely]] {\n";
  out << "        return \"omnibuf: invalid tag\";\n";
  out << "      }\n";
  out << "      tag = t64;\n";
  out << "      pos += tn;\n";
  out << "    }\n";
  out << "    switch (tag) {\n";
  out << "      case ::omnibuf::WireSubMsg: {\n";
  out << "        auto f0 = ::omnibuf::validate_field0(data, pos, ::omnibuf::WireSubMsg, depth, state);\n";
  out << "        if (!f0) return \"omnibuf: invalid Field #0\";\n";
  out << "        pos = f0.value();\n";
  out << "        break;\n";
  out << "      }\n";

  auto emit_oneof_activate = [&](size_t field_idx, std::string_view ind) {
    const auto& f = msg.fields[field_idx];
    if (!is_real_oneof_field(f)) return;
    const auto& ro = plan.real_oneofs[plan.oneof_idx_to_plan.at(*f.oneof_index)];
    const std::string case_val = ro.enum_name + "::k" + to_pascal_case(f.name);
    out << ind << "if (this->" << ro.member_var << " != " << case_val << ") {\n";
    for (size_t sib_fi : ro.field_indices) {
      if (sib_fi == field_idx) continue;
      emit_clear_borrowed_member(out, msg.fields[sib_fi], "this->" + plan.field_idents[sib_fi],
                                 false, rec, catalog, std::string(ind) + "  ");
      const size_t sw = sib_fi >> 6;
      const uint64_t sb = uint64_t{1} << (sib_fi & 63u);
      out << ind << "  seen_words[" << sw << "] &= ~" << sb << "ULL;\n";
    }
    out << ind << "  this->" << ro.member_var << " = " << case_val << ";\n";
    out << ind << "}\n";
  };

  for (size_t idx = 0; idx < msg.fields.size(); ++idx) {
    const auto& f = msg.fields[idx];
    const std::string ident = "this->" + plan.field_idents[idx];
    const uint64_t fnum = f.number;
    const bool is_repeated = (f.label == FieldLabel::Repeated);
    const size_t word_idx = idx >> 6;
    const uint64_t bit_mask = uint64_t{1} << (idx & 63u);

    if (f.type == FieldType::Message) {
      const std::string target = trim_leading_dot(f.type_name);
      auto map_it = catalog.map_entries.find(target);
      if (map_it != catalog.map_entries.end()) {
        const auto& mi = map_it->second;
        const uint64_t case_tag = (fnum << 4) | omnibuf::WireMap;
        out << "      case " << case_tag << "ULL: {\n";
        out << "        if (depth + 1 > state.opts.max_depth) [[unlikely]] return \"omnibuf: max nesting depth exceeded\";\n";
        out << "        const auto mr = ::omnibuf::read_len_slice_fast(data, pos, 3);\n";
        out << "        if (!mr) [[unlikely]] return mr.err;\n";
        out << "        if constexpr (ClearUnseen) {\n";
        out << "          if ((seen_words[" << word_idx << "] & " << bit_mask << "ULL) == 0) "
            << ident << ".clear();\n";
        out << "          seen_words[" << word_idx << "] |= " << bit_mask << "ULL;\n";
        out << "        }\n";
        if (mi.val_type == FieldType::Message) {
          out << "        if (!::omnibuf::decode_submsg_map_body<" << wire_const_expr(mi.key_type)
              << ">(" << ident << ", mr.span(), [&](std::span<const uint8_t> sb, auto& sv) {\n";
          out << "          return sv.template decode_omnibuf_impl<false>(sb, depth + 2, false, state) == nullptr;\n";
          out << "        }, &state)) [[unlikely]] return \"omnibuf: invalid map body\";\n";
        } else {
          out << "        if (!::omnibuf::decode_scalar_map_body<" << wire_const_expr(mi.key_type)
              << ", " << wire_const_expr(mi.val_type) << ">(" << ident
              << ", mr.span(), &state)) [[unlikely]] return \"omnibuf: invalid map body\";\n";
        }
        out << "        pos = mr.next_pos;\n";
        out << "        break;\n";
        out << "      }\n";
        continue;
      }

      if (is_repeated) {
        const uint64_t case_tag = (fnum << 4) | omnibuf::WireArray;
        out << "      case " << case_tag << "ULL: {\n";
        out << "        if (depth + 1 > state.opts.max_depth) [[unlikely]] return \"omnibuf: max nesting depth exceeded\";\n";
        out << "        const auto ar = ::omnibuf::read_len_slice_fast(data, pos, 2);\n";
        out << "        if (!ar) [[unlikely]] return ar.err;\n";
        out << "        const auto body = ar.span();\n";
        out << "        const auto hdr = ::omnibuf::parse_array_header(body);\n";
        out << "        if (!hdr.ok || hdr.elem_wt != ::omnibuf::WireSubMsg) [[unlikely]] return \"omnibuf: invalid submsg array header\";\n";
        out << "        if (!state.charge_elements(hdr.count)) [[unlikely]] return \"omnibuf: max decoded elements exceeded\";\n";
        out << "        bool replace_sub = false;\n";
        out << "        if constexpr (ClearUnseen) {\n";
        out << "          if ((seen_words[" << word_idx << "] & " << bit_mask
            << "ULL) == 0) replace_sub = true;\n";
        out << "          seen_words[" << word_idx << "] |= " << bit_mask << "ULL;\n";
        out << "        }\n";
        out << "        size_t p = hdr.pos;\n";
        out << "        if (hdr.count <= 64u) [[likely]] {\n";
        out << "          if (replace_sub) {\n";
        out << "            const size_t existing_sz = " << ident << ".size();\n";
        out << "            const size_t reuse_n = std::min(existing_sz, hdr.count);\n";
        out << "            if (hdr.count != existing_sz) " << ident << ".resize(hdr.count);\n";
        out << "            auto* out_elems = " << ident << ".data();\n";
        out << "            for (size_t i = 0; i < reuse_n; ++i) {\n";
        out << "              const auto es = ::omnibuf::read_len_slice_fast(body, p, 0);\n";
        out << "              if (!es) [[unlikely]] return es.err;\n";
        out << "              const char* dr = out_elems[i].decode_omnibuf_raw(es.span(), depth + 2, false, false, state);\n";
        out << "              if (dr != nullptr) [[unlikely]] return dr;\n";
        out << "              p = es.next_pos;\n";
        out << "            }\n";
        out << "            for (size_t i = reuse_n; i < hdr.count; ++i) {\n";
        out << "              const auto es = ::omnibuf::read_len_slice_fast(body, p, 0);\n";
        out << "              if (!es) [[unlikely]] return es.err;\n";
        out << "              const char* dr = out_elems[i].template decode_omnibuf_impl<false>(es.span(), depth + 2, false, state);\n";
        out << "              if (dr != nullptr) [[unlikely]] return dr;\n";
        out << "              p = es.next_pos;\n";
        out << "            }\n";
        out << "          } else {\n";
        out << "            const size_t old_sz = " << ident << ".size();\n";
        out << "            " << ident << ".resize(old_sz + hdr.count);\n";
        out << "            auto* out_elems = " << ident << ".data() + old_sz;\n";
        out << "            for (size_t i = 0; i < hdr.count; ++i) {\n";
        out << "              const auto es = ::omnibuf::read_len_slice_fast(body, p, 0);\n";
        out << "              if (!es) [[unlikely]] return es.err;\n";
        out << "              const char* dr = out_elems[i].template decode_omnibuf_impl<false>(es.span(), depth + 2, false, state);\n";
        out << "              if (dr != nullptr) [[unlikely]] return dr;\n";
        out << "              p = es.next_pos;\n";
        out << "            }\n";
        out << "          }\n";
        out << "        } else {\n";
        out << "          if (replace_sub) " << ident << ".clear();\n";
        out << "          " << ident << ".reserve(::omnibuf::bounded_reserve_target(" << ident
            << ".capacity(), " << ident << ".size(), hdr.count));\n";
        out << "          for (size_t i = 0; i < hdr.count; ++i) {\n";
        out << "            const auto es = ::omnibuf::read_len_slice_fast(body, p, 0);\n";
        out << "            if (!es) [[unlikely]] return es.err;\n";
        out << "            auto& elem = " << ident << ".emplace_back();\n";
        out << "            const char* dr = elem.template decode_omnibuf_impl<false>(es.span(), depth + 2, false, state);\n";
        out << "            if (dr != nullptr) [[unlikely]] return dr;\n";
        out << "            p = es.next_pos;\n";
        out << "          }\n";
        out << "        }\n";
        out << "        if (p != body.size()) [[unlikely]] return \"omnibuf: trailing bytes in submsg array\";\n";
        out << "        pos = ar.next_pos;\n";
        out << "        break;\n";
        out << "      }\n";
        continue;
      }

      const uint64_t case_tag = (fnum << 4) | omnibuf::WireSubMsg;
      out << "      case " << case_tag << "ULL: {\n";
      out << "        const auto sr = ::omnibuf::read_len_slice_fast(data, pos, 0);\n";
      out << "        if (!sr) [[unlikely]] return sr.err;\n";
      emit_oneof_activate(idx, "        ");
      out << "        const bool merge_sub = merge || ((seen_words[" << word_idx << "] & "
          << bit_mask << "ULL) != 0);\n";
      out << "        seen_words[" << word_idx << "] |= " << bit_mask << "ULL;\n";
      out << "        const char* dr = nullptr;\n";
      out << "        if (!" << ident << ".has_value()) {\n";
      out << "          " << ident << ".emplace();\n";
      out << "          dr = " << ident
          << "->template decode_omnibuf_impl<false>(sr.span(), depth + 1, merge_sub, state);\n";
      out << "        } else {\n";
      out << "          dr = " << ident
          << "->decode_omnibuf_raw(sr.span(), depth + 1, merge_sub, false, state);\n";
      out << "        }\n";
      out << "        if (dr != nullptr) [[unlikely]] return dr;\n";
      out << "        pos = sr.next_pos;\n";
      out << "        break;\n";
      out << "      }\n";
      continue;
    }

    if (is_repeated) {
      const uint64_t case_tag = (fnum << 4) | omnibuf::WireArray;
      out << "      case " << case_tag << "ULL: {\n";
      out << "        if (depth + 1 > state.opts.max_depth) [[unlikely]] return \"omnibuf: max nesting depth exceeded\";\n";
      out << "        const auto ar = ::omnibuf::read_len_slice_fast(data, pos, 2);\n";
      out << "        if (!ar) [[unlikely]] return ar.err;\n";
      out << "        if constexpr (ClearUnseen) {\n";
      out << "          if ((seen_words[" << word_idx << "] & " << bit_mask << "ULL) == 0) "
          << ident << ".clear();\n";
      out << "          seen_words[" << word_idx << "] |= " << bit_mask << "ULL;\n";
      out << "        }\n";
      switch (f.type) {
        case FieldType::String:
          out << "        if (!::omnibuf::append_string_view_arr_body(" << ident
              << ", ar.span(), &state)) [[unlikely]] return \"omnibuf: invalid string array\";\n";
          break;
        case FieldType::Bytes:
          out << "        if (!::omnibuf::append_bytes_view_arr_body(" << ident
              << ", ar.span(), &state)) [[unlikely]] return \"omnibuf: invalid bytes array\";\n";
          break;
        case FieldType::Bool:
          out << "        if (!::omnibuf::append_bool_arr_body(" << ident
              << ", ar.span(), &state)) [[unlikely]] return \"omnibuf: invalid bool array\";\n";
          break;
        case FieldType::Uint32:
        case FieldType::Uint64:
          out << "        if (!::omnibuf::append_uint_arr_body(" << ident
              << ", ar.span(), &state)) [[unlikely]] return \"omnibuf: invalid uint array\";\n";
          break;
        case FieldType::Int32:
        case FieldType::Sint32:
        case FieldType::Int64:
        case FieldType::Sint64:
        case FieldType::Enum:
          out << "        if (!::omnibuf::append_sint_arr_body(" << ident
              << ", ar.span(), &state)) [[unlikely]] return \"omnibuf: invalid sint array\";\n";
          break;
        case FieldType::Fixed32:
          out << "        if (!::omnibuf::append_fixed32_arr_body(" << ident
              << ", ar.span(), ::omnibuf::WireFixed32, &state)) [[unlikely]] return \"omnibuf: invalid fixed32 array\";\n";
          break;
        case FieldType::Sfixed32:
          out << "        if (!::omnibuf::append_fixed32_arr_body(" << ident
              << ", ar.span(), ::omnibuf::WireSfixed32, &state)) [[unlikely]] return \"omnibuf: invalid sfixed32 array\";\n";
          break;
        case FieldType::Float:
          out << "        if (!::omnibuf::append_fixed32_arr_body(" << ident
              << ", ar.span(), ::omnibuf::WireFloat32, &state)) [[unlikely]] return \"omnibuf: invalid float32 array\";\n";
          break;
        case FieldType::Fixed64:
          out << "        if (!::omnibuf::append_fixed64_arr_body(" << ident
              << ", ar.span(), ::omnibuf::WireFixed64, &state)) [[unlikely]] return \"omnibuf: invalid fixed64 array\";\n";
          break;
        case FieldType::Sfixed64:
          out << "        if (!::omnibuf::append_fixed64_arr_body(" << ident
              << ", ar.span(), ::omnibuf::WireSfixed64, &state)) [[unlikely]] return \"omnibuf: invalid sfixed64 array\";\n";
          break;
        case FieldType::Double:
          out << "        if (!::omnibuf::append_fixed64_arr_body(" << ident
              << ", ar.span(), ::omnibuf::WireFloat64, &state)) [[unlikely]] return \"omnibuf: invalid float64 array\";\n";
          break;
        default:
          break;
      }
      out << "        pos = ar.next_pos;\n";
      out << "        break;\n";
      out << "      }\n";
      continue;
    }

    const std::string cpp_t = scalar_cpp_type(f, catalog);
    if (f.type == FieldType::Bool) {
      const uint64_t tag_false = (fnum << 4) | omnibuf::WireBoolFalse;
      const uint64_t tag_true = (fnum << 4) | omnibuf::WireBoolTrue;
      out << "      case " << tag_false << "ULL: {\n";
      emit_oneof_activate(idx, "        ");
      out << "        " << ident << " = false;\n";
      out << "        if constexpr (ClearUnseen) seen_words[" << word_idx << "] |= " << bit_mask
          << "ULL;\n";
      out << "        break;\n";
      out << "      }\n";
      out << "      case " << tag_true << "ULL: {\n";
      emit_oneof_activate(idx, "        ");
      out << "        " << ident << " = true;\n";
      out << "        if constexpr (ClearUnseen) seen_words[" << word_idx << "] |= " << bit_mask
          << "ULL;\n";
      out << "        break;\n";
      out << "      }\n";
      continue;
    }

    const uint8_t wt = scalar_wire_const(f.type);
    const uint64_t case_tag = (fnum << 4) | wt;
    out << "      case " << case_tag << "ULL: {\n";
    switch (f.type) {
      case FieldType::Uint32:
      case FieldType::Uint64:
        out << "        uint64_t v = 0;\n";
        out << "        if (!::omnibuf::read_varint_fast(base, n, pos, v)) [[unlikely]] return \"omnibuf: truncated uint\";\n";
        emit_oneof_activate(idx, "        ");
        out << "        " << ident << " = static_cast<" << cpp_t << ">(v);\n";
        break;
      case FieldType::Int32:
      case FieldType::Sint32:
      case FieldType::Int64:
      case FieldType::Sint64:
      case FieldType::Enum:
        out << "        uint64_t v = 0;\n";
        out << "        if (!::omnibuf::read_varint_fast(base, n, pos, v)) [[unlikely]] return \"omnibuf: truncated sint\";\n";
        emit_oneof_activate(idx, "        ");
        if (f.type == FieldType::Enum) {
          out << "        " << ident << " = static_cast<" << cpp_t
              << ">(static_cast<int32_t>(::omnibuf::decode_zigzag(v)));\n";
        } else {
          out << "        " << ident << " = static_cast<" << cpp_t
              << ">(::omnibuf::decode_zigzag(v));\n";
        }
        break;
      case FieldType::Fixed32:
      case FieldType::Sfixed32:
      case FieldType::Float:
        out << "        if (n - pos < 4) [[unlikely]] return \"omnibuf: truncated 32-bit scalar\";\n";
        out << "        const uint32_t bits = ::omnibuf::read_u32_le(base + pos);\n";
        out << "        pos += 4;\n";
        emit_oneof_activate(idx, "        ");
        if (f.type == FieldType::Float) {
          out << "        " << ident << " = ::omnibuf::bits_to_float32(bits);\n";
        } else {
          out << "        " << ident << " = static_cast<" << cpp_t << ">(bits);\n";
        }
        break;
      case FieldType::Fixed64:
      case FieldType::Sfixed64:
      case FieldType::Double:
        out << "        if (n - pos < 8) [[unlikely]] return \"omnibuf: truncated 64-bit scalar\";\n";
        out << "        const uint64_t bits = ::omnibuf::read_u64_le(base + pos);\n";
        out << "        pos += 8;\n";
        emit_oneof_activate(idx, "        ");
        if (f.type == FieldType::Double) {
          out << "        " << ident << " = ::omnibuf::bits_to_float64(bits);\n";
        } else {
          out << "        " << ident << " = static_cast<" << cpp_t << ">(bits);\n";
        }
        break;
      case FieldType::String:
        out << "        const auto sr = ::omnibuf::read_str_slice_fast(data, pos);\n";
        out << "        if (!sr) [[unlikely]] return sr.err;\n";
        emit_oneof_activate(idx, "        ");
        out << "        " << ident
            << " = std::string_view(reinterpret_cast<const char*>(sr.ptr), sr.len);\n";
        out << "        pos = sr.next_pos;\n";
        break;
      case FieldType::Bytes:
        out << "        const auto br = ::omnibuf::read_len_slice_fast(data, pos, 0);\n";
        out << "        if (!br) [[unlikely]] return br.err;\n";
        emit_oneof_activate(idx, "        ");
        out << "        " << ident << " = br.span();\n";
        out << "        pos = br.next_pos;\n";
        break;
      default:
        break;
    }
    out << "        if constexpr (ClearUnseen) seen_words[" << word_idx << "] |= " << bit_mask
        << "ULL;\n";
    out << "        break;\n";
    out << "      }\n";
  }

  out << "      default: {\n";
  out << "        const uint32_t fnum = static_cast<uint32_t>(tag >> 4);\n";
  out << "        const uint8_t wt = static_cast<uint8_t>(tag & 0x0Fu);\n";
  out << "        if (fnum == 0) [[unlikely]] return \"omnibuf: invalid field number 0\";\n";
  out << "        auto sk = ::omnibuf::validate_value(data, pos, wt, depth, state);\n";
  out << "        if (!sk) [[unlikely]] return \"omnibuf: invalid unknown field\";\n";
  out << "        pos = sk.value();\n";
  out << "        break;\n";
  out << "      }\n";
  out << "    }\n";
  out << "  }\n";

  if (!msg.fields.empty() || !plan.real_oneofs.empty()) {
    out << "  if constexpr (ClearUnseen) {\n";
    if (!msg.fields.empty() && msg.fields.size() <= 64) {
      const uint64_t all_mask =
          (msg.fields.size() == 64) ? ~uint64_t{0} : ((uint64_t{1} << msg.fields.size()) - 1u);
      out << "  if ((seen_words[0] & " << all_mask << "ULL) != " << all_mask << "ULL) {\n";
    } else {
      out << "  {\n";
    }
    for (size_t idx = 0; idx < msg.fields.size(); ++idx) {
      const auto& f = msg.fields[idx];
      const bool is_opt_scalar = is_explicit_optional_scalar(f, rec.is_proto2);
      const size_t word_idx = idx >> 6;
      const uint64_t bit_mask = uint64_t{1} << (idx & 63u);
      out << "    if ((seen_words[" << word_idx << "] & " << bit_mask << "ULL) == 0) {\n";
      emit_clear_borrowed_member(out, f, "this->" + plan.field_idents[idx], is_opt_scalar, rec,
                                 catalog, "      ");
      out << "    }\n";
    }
    for (const auto& ro : plan.real_oneofs) {
      out << "    if (";
      for (size_t j = 0; j < ro.field_indices.size(); ++j) {
        if (j > 0) out << " && ";
        const size_t fi = ro.field_indices[j];
        out << "(seen_words[" << (fi >> 6) << "] & " << (uint64_t{1} << (fi & 63u)) << "ULL) == 0";
      }
      out << ") {\n";
      out << "      this->" << ro.member_var << " = " << ro.enum_name << "::kNotSet;\n";
      out << "    }\n";
    }
    out << "  }\n";
    out << "  }\n";
  }
  out << "  return nullptr;\n";
  out << "}\n\n";
}

GeneratedFile generate_header_for_file(const FileDescriptorProto& file,
                                       const TypeCatalog& catalog,
                                       std::unordered_set<std::string>& defined_messages) {
  std::ostringstream out;
  out << "// Code generated by protoc-gen-omnibuf-cpp. DO NOT EDIT.\n";
  out << "// source: " << file.name << "\n\n";
  out << "#pragma once\n\n";
  out << "#include <array>\n";
  out << "#include <cstddef>\n";
  out << "#include <cstdint>\n";
  out << "#include <map>\n";
  out << "#include <memory>\n";
  out << "#include <optional>\n";
  out << "#include <set>\n";
  out << "#include <span>\n";
  out << "#include <stdexcept>\n";
  out << "#include <string>\n";
  out << "#include <string_view>\n";
  out << "#include <utility>\n";
  out << "#include <vector>\n\n";
  out << "#include \"omnibuf/decoder.hpp\"\n";
  out << "#include \"omnibuf/encoder.hpp\"\n";
  out << "#include \"omnibuf/field0.hpp\"\n";
  out << "#include \"omnibuf/opaque.hpp\"\n";
  out << "#include \"omnibuf/struct_codec.hpp\"\n";
  out << "#include \"omnibuf/varint.hpp\"\n";

  for (const auto& dep : file.dependencies) {
    if (dep.rfind("google/protobuf/", 0) == 0) continue;
    out << "#include \"" << header_output_path(dep) << "\"\n";
  }
  out << "\n";

  const std::string cpp_ns = proto_package_to_cpp_ns(file.package);
  if (!cpp_ns.empty()) {
    out << "namespace " << cpp_ns << " {\n\n";
  }

  for (const auto& e : file.enum_types) {
    emit_enum(out, e, "");
  }

  const auto sorted_top = topo_sort_siblings(file.package, file.message_types, catalog);
  for (const DescriptorProto* m : sorted_top) {
    out << "struct " << sanitize_basic_ident(m->name) << ";\n";
  }
  if (!sorted_top.empty()) {
    out << "\n";
  }

  std::vector<MessagePlan> ordered_plans;
  std::vector<std::string> pending_defined;
  for (const DescriptorProto* m : sorted_top) {
    emit_struct_declaration_recursive(out, file.package, *m, catalog, defined_messages,
                                      pending_defined, ordered_plans, "");
  }

  for (const auto& plan : ordered_plans) {
    emit_struct_methods(out, plan, catalog);
  }

  for (const auto& plan : ordered_plans) {
    out << "class " << plan.rec->opaque_ident << ";\n";
  }
  for (const auto& plan : ordered_plans) {
    out << "struct " << plan.rec->view_ident << ";\n";
  }
  for (const auto& plan : ordered_plans) {
    out << "struct " << plan.rec->borrowed_ident << ";\n";
  }
  if (!ordered_plans.empty()) {
    out << "\n";
  }

  std::ostringstream opaque_classes_out;
  std::ostringstream opaque_methods_out;
  for (const auto& plan : ordered_plans) {
    emit_opaque_class(opaque_classes_out, opaque_methods_out, plan, catalog);
  }
  out << opaque_classes_out.str();
  out << opaque_methods_out.str();

  std::ostringstream view_structs_out;
  std::ostringstream view_methods_out;
  for (const auto& plan : ordered_plans) {
    emit_view_struct(view_structs_out, view_methods_out, plan, catalog);
  }
  out << view_structs_out.str();
  out << view_methods_out.str();

  std::ostringstream borrowed_structs_out;
  std::ostringstream borrowed_methods_out;
  for (const auto& plan : ordered_plans) {
    emit_borrowed_struct(borrowed_structs_out, plan, catalog);
    emit_borrowed_methods(borrowed_methods_out, plan, catalog);
  }
  out << borrowed_structs_out.str();
  out << borrowed_methods_out.str();

  if (!cpp_ns.empty()) {
    out << "}  // namespace " << cpp_ns << "\n";
  }

  return GeneratedFile{
      .name = header_output_path(file.name),
      .content = out.str(),
  };
}

std::vector<uint8_t> read_all_stdin() {
  std::vector<uint8_t> buf;
  uint8_t chunk[16384];
#ifdef _WIN32
  (void)_setmode(_fileno(stdin), _O_BINARY);
  while (true) {
    const size_t n = std::fread(chunk, 1, sizeof(chunk), stdin);
    if (n > 0) {
      buf.insert(buf.end(), chunk, chunk + n);
    }
    if (n < sizeof(chunk)) {
      break;
    }
  }
#else
  while (true) {
    const ssize_t n = ::read(STDIN_FILENO, chunk, sizeof(chunk));
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n == 0) break;
    buf.insert(buf.end(), chunk, chunk + n);
  }
#endif
  return buf;
}

bool write_all_stdout(std::span<const uint8_t> data) {
#ifdef _WIN32
  (void)_setmode(_fileno(stdout), _O_BINARY);
  const size_t n = std::fwrite(data.data(), 1, data.size(), stdout);
  if (n != data.size()) return false;
  return std::fflush(stdout) == 0;
#else
  size_t written = 0;
  while (written < data.size()) {
    const ssize_t n = ::write(STDOUT_FILENO, data.data() + written, data.size() - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    written += static_cast<size_t>(n);
  }
  return true;
#endif
}

}  // namespace

int main() {
  const std::vector<uint8_t> input = read_all_stdin();
  auto req_res = omnibuf::proto::parse_code_generator_request(input);
  if (!req_res) {
    const auto err_bytes =
        omnibuf::proto::encode_code_generator_response({}, req_res.error());
    (void)write_all_stdout(err_bytes);
    return 0;
  }

  const auto& req = req_res.value();
  const std::unordered_set<std::string> targets(req.files_to_generate.begin(),
                                                req.files_to_generate.end());

  const TypeCatalog catalog = build_catalog(req);

  for (const auto& file : req.proto_files) {
    if (!targets.contains(file.name)) continue;
    if (auto err = validate_target_file(file, catalog)) {
      const auto err_bytes = omnibuf::proto::encode_code_generator_response({}, *err);
      (void)write_all_stdout(err_bytes);
      return 0;
    }
  }

  std::unordered_map<std::string, const FileDescriptorProto*> files_by_name;
  for (const auto& file : req.proto_files) {
    files_by_name[file.name] = &file;
  }

  std::vector<GeneratedFile> outputs;
  outputs.reserve(req.files_to_generate.size());
  for (const auto& file : req.proto_files) {
    if (!targets.contains(file.name)) continue;

    // Populate defined_messages only from transitive dependencies of this target file.
    std::unordered_set<std::string> dep_files;
    std::vector<std::string> worklist(file.dependencies.begin(), file.dependencies.end());
    while (!worklist.empty()) {
      std::string dep = std::move(worklist.back());
      worklist.pop_back();
      if (dep == file.name || !dep_files.insert(dep).second) continue;
      auto it = files_by_name.find(dep);
      if (it != files_by_name.end()) {
        for (const auto& sub_dep : it->second->dependencies) {
          if (!dep_files.contains(sub_dep) && sub_dep != file.name) {
            worklist.push_back(sub_dep);
          }
        }
      }
    }

    std::unordered_set<std::string> file_defined;
    for (const auto& [full_name, rec] : catalog.messages) {
      if (dep_files.contains(rec.source_file)) {
        file_defined.insert(full_name);
      }
    }

    outputs.push_back(generate_header_for_file(file, catalog, file_defined));
  }

  const auto resp_bytes = omnibuf::proto::encode_code_generator_response(outputs);
  if (!write_all_stdout(resp_bytes)) {
    return 1;
  }
  return 0;
}
