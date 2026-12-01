#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// The fragment *library* (ported from sg_library.py): a preview becomes a
// content-addressed template record, and a library file is re-checked entry by
// entry.  Saving establishes exactly one capability - `library_persistence` - and
// the entry says so in `established`/`not_established`/`limits`, because storing a
// boundary preview is not the same as proving its semantics.
using Json = nlohmann::json;

inline constexpr const char* kTemplateSchema = "sigflow.ir/component-template/1";
inline constexpr const char* kTemplateLibrarySchema = "sigflow.ir/component-library/1";
inline constexpr const char* kTemplateEntriesKey = "templates";

// Structural validation of one fragment preview.  Returns
// {"ok":true} or {"ok":false,"problems":[{"code","message","path"}]}.
Json ValidateFragment(const Json& fragment);

// "tmpl-" + first 16 hex chars of sha256(canonical {name, version}).
std::string TemplateId(const std::string& name, int version);

// "sha256:" + sha256 of the canonical entry minus its own `digest`.
std::string EntryDigest(const Json& entry);

// Validates the fragment, the name (a Verilog identifier) and the version (>= 1),
// then builds the template record with its digest.
Json BuildEntry(const Json& fragment, const std::string& name, int version = 1);

// Re-checks a library document: schema, every entry's name/version and every stored
// digest.  Never throws for a malformed document; the report says what is wrong.
Json VerifyLibrary(const Json& library);

}  // namespace sigflow::graph_edit
