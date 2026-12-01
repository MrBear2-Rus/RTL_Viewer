#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Library component -> Verilog, for the C++ path (ported from sg_emit.py).
//
// The body comes from evidence, never from a guess:
//   * a definition with a **table** is emitted as `case ({inputs})` with one arm per
//     row, so the RTL can be checked row-for-row against the library;
//   * a definition with only **expressions** (a width-parameterised gate) is emitted
//     as those expressions verbatim, with its parameters;
//   * a sequential definition is refused: its clock/reset polarity is the library's
//     to declare, and inferring it from a port name is exactly the guess this
//     product does not make.
using Json = nlohmann::json;

// `definition` is one entry of the library's `definitions`, `behaviour` its
// behaviour block (may be null). Returns {"ok":true,"module":...,"rows":[...]} or
// {"ok":false,"refusal":{"code","message"}}.
Json EmitDefinition(const Json& definition, const Json& behaviour);

// Emits a definition resolved by name from a whole library document.
Json EmitLibraryEntry(const Json& library, const std::string& name);

}  // namespace sigflow::graph_edit
