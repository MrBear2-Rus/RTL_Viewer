#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U6.1: multi-file buffers.
//
// The editor keeps every file it has opened in memory, so a build can be started from
// exactly what the user sees - never from a half-saved disk.  Two properties matter and
// are tested:
//   * a **frozen snapshot** is a deep copy: editing a buffer afterwards cannot change a
//     build that was already asked for;
//   * every buffer carries the encoding it was loaded with and the digest of the bytes on
//     disk, so "the file changed under us" is detectable instead of silent.
using Json = nlohmann::json;

inline constexpr const char* kBufferSchema = "sigflow.ir/buffer-set/1";

// An empty buffer set.
Json CreateBufferSet();

// Loads `paths` from disk into a new set.  A file that cannot be read is an entry with
// `readable: false` and its reason - a buffer set never pretends a file exists.
Json LoadBufferSet(const std::vector<std::string>& paths);

// The text of one buffer (empty when the path is not in the set).
Json BufferText(const Json& set, const std::string& path);

// Replaces a buffer's text.  The snapshot digest changes; `dirty` becomes true when the
// new text differs from what was saved.
Json SetBufferText(const Json& set, const std::string& path, const std::string& text);

// Writes one buffer back to disk (or to `to` when given), keeping its encoding.
Json SaveBuffer(const Json& set, const std::string& path, const std::string& to = "");

// A frozen copy for a build: same texts, marked frozen, with a digest over all of them.
Json FreezeBufferSet(const Json& set);

// Whether any file changed on disk since it was loaded (or since the snapshot was taken).
// Refusals list the paths, because "something changed" is not actionable.
Json CompareBufferSetToDisk(const Json& set);

// Per-file diagnostics from the scanner (unknown constructs, unbalanced blocks).
Json BufferDiagnostics(const Json& set);

}  // namespace sigflow::graph_edit
