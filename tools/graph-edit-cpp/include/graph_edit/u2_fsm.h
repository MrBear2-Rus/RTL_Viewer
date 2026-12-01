#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// FSM records for the C++ path (the engine-independent half of sg_fsm.py).
//
// The frozen state-machine export is `fsm_export -origenc`, whose KISS2 file keeps
// the *original* state encodings, so an encoding is evidence rather than a `s0`/`s1`
// label, and a don't-care input bit stays `-` instead of becoming an invented
// condition.  This module parses that file and shapes the report; running the export
// itself needs the engine, and a refusal is a value, never a guess.
using Json = nlohmann::json;

inline constexpr const char* kFsmSchema = "sigflow.ir/fsm-records/1";

// Parses one KISS2 document.  Returns {"ok":true, "inputs", "outputs",
// "transitions_declared", "states_declared", "states", "reset", "transitions",
// "state_outputs"} or {"ok":false,"refusal":{"code","message"}}.
Json ParseKiss2(const std::string& text);

// The export log names each extracted FSM; this pulls the (fsm, module) pairs out in
// the order Yosys wrote them.
Json ParseFsmExtractions(const std::string& log);

// The rejected candidates (`Not marking X as FSM state register: reason`), with the
// qualified name split into module and state.
Json ParseFsmRejections(const std::string& log);

// Assembles one exported FSM record from its KISS2 text and the log.
Json FsmExportRecord(const std::string& name, const std::string& module,
                     const std::string& file, const std::string& kiss2_text);

// The whole report: exported FSMs, rejected candidates, counts and, when nothing was
// found, the note that says why rather than pretending there is no machine.
Json FsmReport(const Json& fsms, const Json& rejected, const std::string& log_tail);

// Exports this project's state machines with the embedded engine and parses what it
// wrote: the same snapshot plus `fsm_detect`/`fsm_extract`/`fsm_export -origenc`,
// so the encodings stay original and the editable graph is untouched.  A refusal is
// a value (`fsm.freeze_failed`, `fsm.export_failed`, `fsm.no_engine_output`).
Json ExportFsms(const std::string& config_path, const std::string& work_directory);

}  // namespace sigflow::graph_edit
