"""End-to-end project inputs: multiple buffers, includes, defines, and top selection."""
import json
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[4]
ENGINE = ROOT / "build-local" / "rtl-engine" / "rtl-engine.exe"
YOSYS = ROOT / "external" / "fpga-tools" / "runtime" / "yosys" / "bin" / "yosys.exe"

with tempfile.TemporaryDirectory(prefix="rtl project ") as tmp:
    work = Path(tmp)
    (work / "defs.vh").write_text("`define PICK a\n", encoding="utf-8")
    child = work / "child.v"
    child.write_text("module child(input a, output y); assign y = ~a; endmodule\n", encoding="utf-8")
    top = work / "different name.v"
    top.write_text('`include "defs.vh"\nmodule root(input a, output y); '
                   'child u(.a(`PICK), .y(y)); endmodule\n', encoding="utf-8")
    output = work / "result.json"
    deps = work / "deps.json"
    cmd = [str(ENGINE), "--project", str(output), "--source", child.as_posix(), "--source", top.as_posix(),
           "--include", work.as_posix(), "--define", "EXAMPLE=1", "--dependencies", str(deps),
           "--top", "root"]
    subprocess.run(cmd, check=True, capture_output=True, text=True)
    included = json.loads(deps.read_text(encoding="utf-8"))
    assert len(included) == 1 and Path(included[0]["path"]).name == "defs.vh"
    assert included[0]["contents"] == "`define PICK a\n"
    actual = json.loads(output.read_text(encoding="utf-8"))["modules"]
    script = work / "reference.ys"
    reference = work / "reference.json"
    # Yosys command arguments are individually quoted to preserve spaces.
    script.write_text(f'read_verilog -I "{work.as_posix()}" -D EXAMPLE=1 "{child.as_posix()}"\n'
                      f'read_verilog -I "{work.as_posix()}" -D EXAMPLE=1 "{top.as_posix()}"\n'
                      f'hierarchy -check -top root\nproc\nopt\ncheck -assert\n'
                      f'write_json "{reference.as_posix()}"\n', encoding="utf-8")
    subprocess.run([str(YOSYS), "-q", "-s", str(script)], check=True, capture_output=True, text=True)
    expected = json.loads(reference.read_text(encoding="utf-8"))["modules"]
    assert actual == expected, "project netlist differs from the upstream flow"
    no_top = [arg for arg in cmd[:-2]]
    subprocess.run(no_top, check=True, capture_output=True, text=True)
    assert "root" in json.loads(output.read_text(encoding="utf-8"))["modules"]
    bad = subprocess.run(cmd[:-1] + ["missing"], capture_output=True, text=True)
    assert bad.returncode != 0 and bad.stderr, "invalid top must return diagnostics"
    request = work / "buffer-request.json"
    reply = work / "buffer-result.json"
    virtual_top = work / "never-saved" / "top.v"
    virtual_header = work / "never-saved" / "defs.vh"
    payload = {"top": "root", "use_frozen_includes": True,
               "sources": [{"filename": virtual_top.as_posix(),
                            "contents": '`include "defs.vh"\nmodule root(input a, output y); assign y = `PICK; endmodule'}],
               "frozen_includes": [{"filename": virtual_header.as_posix(), "contents": "`define PICK ~a\n"}]}
    request.write_text(json.dumps(payload), encoding="utf-8")
    result = subprocess.run([str(ENGINE), "--project-json", str(request), str(reply)], capture_output=True, text=True)
    assert result.returncode == 0, result.stderr
    result_doc = json.loads(reply.read_text(encoding="utf-8"))
    assert result_doc["ok"] and "$not" in result_doc["netlist"]
    assert result_doc["includes"][0]["contents"] == "`define PICK ~a\n"
    assert not virtual_top.exists() and not virtual_header.exists()
    virtual_header.parent.mkdir()
    virtual_header.write_text("`define PICK a\n", encoding="utf-8")
    result = subprocess.run([str(ENGINE), "--project-json", str(request), str(reply)], capture_output=True, text=True)
    assert result.returncode == 0 and "$not" in json.loads(reply.read_text(encoding="utf-8"))["netlist"], \
        "frozen include must override a conflicting disk file"
    payload["frozen_includes"] = []
    request.write_text(json.dumps(payload), encoding="utf-8")
    result = subprocess.run([str(ENGINE), "--project-json", str(request), str(reply)], capture_output=True, text=True)
    assert result.returncode == 1 and not json.loads(reply.read_text(encoding="utf-8"))["ok"]

    # M1 验收：同一工程的“内存缓冲区重放”与“磁盘构建”网表一致。
    disk_payload = {
        "top": "root",
        "use_frozen_includes": True,
        "sources": [
            {"filename": child.as_posix(), "contents": child.read_text(encoding="utf-8")},
            {"filename": top.as_posix(), "contents": top.read_text(encoding="utf-8")},
        ],
        "frozen_includes": [
            {"filename": (work / "defs.vh").as_posix(),
             "contents": (work / "defs.vh").read_text(encoding="utf-8")},
        ],
        "defines": ["EXAMPLE=1"],
    }
    request.write_text(json.dumps(disk_payload), encoding="utf-8")
    result = subprocess.run([str(ENGINE), "--project-json", str(request), str(reply)], capture_output=True, text=True)
    assert result.returncode == 0, result.stderr
    replay_modules = json.loads(json.loads(reply.read_text(encoding="utf-8"))["netlist"])["modules"]
    assert replay_modules == actual, "buffer replay must match the disk build netlist"
    print("PASSED: multi-file project, include, define, explicit/auto top, buffer replay == disk, missing input")
