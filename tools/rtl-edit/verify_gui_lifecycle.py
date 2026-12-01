"""Run the real Frame's async draft, rollback and timeout paths on disposable files."""
import subprocess
import tempfile
from pathlib import Path


def _repo_root(start):
    """Walk up to the repository root (build-local or external/fpga-tools)."""
    for candidate in [start, *start.parents]:
        if (candidate / "build-local").is_dir() or (candidate / "external" / "fpga-tools").is_dir():
            return candidate
    return start


ROOT = _repo_root(Path(__file__).resolve().parent)
VIEWER = ROOT / "build-local" / "rtlviewer.exe"
with tempfile.TemporaryDirectory(prefix="rtlviewer-lifecycle-") as tmp:
    work = Path(tmp)
    original = b"module m(input a, output y); assign y = a; endmodule\n"
    (work / "buffer.v").write_bytes(original)
    with (work / "slow.v").open("w", encoding="utf-8") as out:
        out.write("module slow(input [31:0] a, output [31:0] y);\nwire [31:0] w0 = a;\n")
        for i in range(1, 12001):
            out.write(f"wire [31:0] w{i} = (w{i-1} + 32'd{i}) ^ (w{i-1} << 1);\n")
        out.write("assign y = w12000; endmodule\n")
    report = work / "result.txt"
    result = subprocess.run([str(VIEWER), "--gui-selftest", str(work), str(report)],
                            capture_output=True, text=True, timeout=55)
    text = report.read_text(encoding="utf-8") if report.exists() else "no report"
    if result.returncode or not text.startswith("PASS") or (work / "buffer.v").read_bytes() != original:
        trace = (work / "trace.log").read_text(encoding="utf-8") if (work / "trace.log").exists() else "no trace"
        raise SystemExit(f"FAILED: rc={result.returncode}, report={text}, trace={trace}, stderr={result.stderr}")
    print(text.strip())
