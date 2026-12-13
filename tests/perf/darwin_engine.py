"""Compare mprotect latency with concurrent Shadow entries on Apple Silicon."""
from pathlib import Path

from darwin_bench import run

if __name__ == "__main__":
    source = Path(__file__).resolve().parents[1] / "elf-runtime/fixtures/darwin_engine_contention.c"
    run(source, {"mprotect.mean", "mprotect.p99"}, "ns/call", probe_args=("--bench",))
