"""Benchmark Mach messages and pipe handoffs in native macOS and VMIA."""
from darwin_bench import run

if __name__ == "__main__":
    run(__file__, {"mach.local", "mach.first", "mach.last", "mach.thread", "mach.process",
                   "pipe.thread", "pipe.process"}, "ns/round-trip",
        crowded_cases={"mach.local", "mach.first", "mach.last", "mach.process", "pipe.process"})
