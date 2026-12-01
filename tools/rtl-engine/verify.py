
"""Compare extracted engine netlists with the bundled upstream executable."""
import json
import os
from pathlib import Path
import subprocess
import sys

def _repo_root(start):
    """Walk up to the repository root (build-local or external/fpga-tools)."""
    for candidate in [start, *start.parents]:
        if (candidate / "build-local").is_dir() or (candidate / "external" / "fpga-tools").is_dir():
            return candidate
    return start


root = _repo_root(Path(__file__).resolve().parent)
build = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else root/'build-local/rtl-engine'
out = build/'verification'
out.mkdir(exist_ok=True)
env = dict(os.environ, TEMP=str(out), TMP=str(out))
engine = build/'rtl-engine.exe'
yosys = root/'external/fpga-tools/runtime/yosys/bin/yosys.exe'
cases = [('probe', root/'Lab_Bear2/samples/probe/probe.v'),
         ('uart_fsm', root/'Lab_Bear2/samples/uart_fsm/uart_fsm.v'),
         ('min_led_uart_top', root/'examples/tracebridge_tangnano9k/rtl/min_led_uart_top.v')]
flags = getattr(subprocess, 'CREATE_NO_WINDOW', 0)
for top, source in cases:
    generated = out/f'{top}.json'
    reference = out/f'{top}_reference.json'
    subprocess.run([str(engine), source.as_posix(), top, str(generated)], check=True, env=env, creationflags=flags)
    script = out/f'{top}.ys'
    script.write_text(f'read_verilog "{source.as_posix()}"\nhierarchy -check -top {top}\nproc\nopt\ncheck -assert\nwrite_json "{reference.as_posix()}"\n', encoding='utf-8')
    subprocess.run([str(yosys), '-q', '-s', str(script)], check=True, env=env, creationflags=flags)
    actual = json.loads(generated.read_text())['modules']
    expected = json.loads(reference.read_text())['modules']
    assert actual == expected, f'Netlist differs: {generated} vs {reference}'
    print(f'PASS {top}: module netlists identical to upstream (creator metadata excluded)')
