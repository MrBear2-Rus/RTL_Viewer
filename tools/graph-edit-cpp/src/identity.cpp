#include "graph_edit/identity.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string_view>
#include <stdexcept>
#include <set>
#include <vector>

#include "source_map.h"

namespace sigflow::graph_edit {
namespace {
std::array<std::uint8_t, 20> Sha1(std::string_view input) {
    std::vector<std::uint8_t> message(input.begin(), input.end());
    const std::uint64_t bit_length = static_cast<std::uint64_t>(message.size()) * 8;
    message.push_back(0x80);
    while (message.size() % 64 != 56) message.push_back(0);
    for (int i = 7; i >= 0; --i) message.push_back(static_cast<std::uint8_t>(bit_length >> (i * 8)));
    std::uint32_t h0 = 0x67452301, h1 = 0xEFCDAB89, h2 = 0x98BADCFE,
                  h3 = 0x10325476, h4 = 0xC3D2E1F0;
    auto rol = [](std::uint32_t v, unsigned n) { return static_cast<std::uint32_t>((v << n) | (v >> (32 - n))); };
    for (size_t offset = 0; offset < message.size(); offset += 64) {
        std::uint32_t w[80]{};
        for (int i = 0; i < 16; ++i) {
            const size_t p = offset + static_cast<size_t>(i) * 4;
            w[i] = (std::uint32_t(message[p]) << 24) | (std::uint32_t(message[p + 1]) << 16) |
                   (std::uint32_t(message[p + 2]) << 8) | message[p + 3];
        }
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        std::uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            std::uint32_t f, k;
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            const std::uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }
    std::array<std::uint8_t, 20> hash{};
    const std::uint32_t words[] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; ++i) for (int j = 0; j < 4; ++j)
        hash[i * 4 + j] = static_cast<std::uint8_t>(words[i] >> ((3 - j) * 8));
    return hash;
}
}  // namespace

std::string StableObjectId(const std::string& kind,
                           std::initializer_list<std::string> parts) {
    static constexpr std::array<std::uint8_t, 16> name_space = {
        0x0f, 0x3d, 0x5b, 0x8c, 0x6f, 0x2a, 0x4c, 0x1e,
        0x9d, 0x31, 0x5a, 0x7c, 0x2b, 0x4e, 0x6d, 0x80};
    std::string name = kind;
    for (const auto& part : parts) { name.push_back('|'); name += part; }
    std::string input(reinterpret_cast<const char*>(name_space.data()), name_space.size());
    input += name;
    const auto digest = Sha1(input);
    std::array<std::uint8_t, 16> id{};
    std::copy_n(digest.begin(), id.size(), id.begin());
    id[6] = static_cast<std::uint8_t>((id[6] & 0x0f) | 0x50);
    id[8] = static_cast<std::uint8_t>((id[8] & 0x3f) | 0x80);
    std::ostringstream output;
    output << std::hex << std::setfill('0');
    for (size_t i = 0; i < id.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) output << '-';
        output << std::setw(2) << static_cast<unsigned>(id[i]);
    }
    return output.str();
}

std::string ScopedObjectId(const std::string& kind,
                           const std::vector<std::string>& scope_parts) {
    std::string encoded = "sigflow.object-id/2;";
    const auto append = [&](const std::string& part) {
        encoded += std::to_string(part.size());
        encoded.push_back(':');
        encoded += part;
    };
    append(kind);
    for (const auto& part : scope_parts) append(part);
    return sigflow::sync::Sha256Hex(encoded);
}

bool ValidateObjectRef(const ObjectRef& ref, std::string* error) {
    auto fail = [&](const char* reason) { if (error) *error = reason; return false; };
    static const std::set<std::string> kinds = {"definition", "instance", "specialization",
        "declaration", "expression", "use_site", "bit_range"};
    if (ref.snapshot_id.empty() || ref.config_digest.empty() || ref.stable_id.empty() ||
        ref.definition_id.empty() || ref.expected_old_value_digest.empty())
        return fail("object reference is missing a required binding");
    if (!kinds.count(ref.kind)) return fail("unknown object reference kind");
    if (ref.specialization_id.empty() == ref.specialization_absent_reason.empty())
        return fail("provide either a specialization id or its absence reason");
    for (const auto& segment : ref.instance_path)
        if (segment.empty()) return fail("instance path contains an empty segment");
    if (!ref.bit_range.is_null()) {
        if (!ref.bit_range.is_array() || ref.bit_range.size() != 2 ||
            !ref.bit_range[0].is_number_integer() || !ref.bit_range[1].is_number_integer())
            return fail("bit range must be null or a pair of integer indices");
    }
    if (error) error->clear();
    return true;
}

void to_json(nlohmann::json& json, const ObjectRef& ref) {
    json = {{"schema", "sigflow.object-ref/1"}, {"snapshot_id", ref.snapshot_id},
        {"config_digest", ref.config_digest}, {"kind", ref.kind}, {"stable_id", ref.stable_id},
        {"definition_id", ref.definition_id}, {"instance_path", ref.instance_path},
        {"specialization_id", ref.specialization_id.empty() ? nlohmann::json(nullptr) : nlohmann::json(ref.specialization_id)},
        {"specialization_absent_reason", ref.specialization_absent_reason},
        {"bit_range", ref.bit_range}, {"revision", ref.revision},
        {"expected_old_value_digest", ref.expected_old_value_digest}};
}

void from_json(const nlohmann::json& json, ObjectRef& ref) {
    if (!json.is_object() || json.value("schema", std::string{}) != "sigflow.object-ref/1")
        throw std::invalid_argument("unsupported object reference schema");
    ObjectRef parsed;
    json.at("snapshot_id").get_to(parsed.snapshot_id);
    json.at("config_digest").get_to(parsed.config_digest);
    json.at("kind").get_to(parsed.kind);
    json.at("stable_id").get_to(parsed.stable_id);
    json.at("definition_id").get_to(parsed.definition_id);
    json.at("instance_path").get_to(parsed.instance_path);
    const auto& specialization = json.at("specialization_id");
    if (!specialization.is_null()) specialization.get_to(parsed.specialization_id);
    json.at("specialization_absent_reason").get_to(parsed.specialization_absent_reason);
    parsed.bit_range = json.at("bit_range");
    if (!json.at("revision").is_number_unsigned())
        throw std::invalid_argument("revision must be an unsigned integer");
    json.at("revision").get_to(parsed.revision);
    json.at("expected_old_value_digest").get_to(parsed.expected_old_value_digest);
    std::string error;
    if (!ValidateObjectRef(parsed, &error)) throw std::invalid_argument(error);
    ref = std::move(parsed);
}

bool MatchesObjectRefContext(const ObjectRef& ref, const std::string& snapshot_id,
                             const std::string& config_digest, std::uint64_t revision,
                             const std::string& old_value_digest, std::string* error) {
    if (!ValidateObjectRef(ref, error)) return false;
    if (ref.snapshot_id != snapshot_id || ref.config_digest != config_digest ||
        ref.revision != revision || ref.expected_old_value_digest != old_value_digest) {
        if (error) *error = "stale object reference: snapshot, configuration, revision or old value changed";
        return false;
    }
    if (error) error->clear();
    return true;
}
}  // namespace sigflow::graph_edit
