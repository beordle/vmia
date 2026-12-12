"""Benchmark file attributes in native macOS and VMIA."""
from darwin_bench import run

if __name__ == "__main__":
    run(__file__, {"root.caps.fd", "root.mount", "bundle.mount", "bundle.info", "bundle.stat",
                   "resources.access", "resources.open", "timezone.stat", "timezone.open",
                   "framework.lstat", "framework.readlink"}, "ns/call")
