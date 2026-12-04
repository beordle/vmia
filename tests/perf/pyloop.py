"""Guest workload for tests/perf/bench.py (cpu.py-*, app.python): a large call-heavy interpreter,
the host's python3 or Alpine's in the benchmark rootfs, both dynamically linked. Prints the
milliseconds each part took."""

import time


def fib(n):
    return n if n < 2 else fib(n - 1) + fib(n - 2)


start = time.perf_counter()
fib(25)
calls = time.perf_counter() - start

start = time.perf_counter()
table = {}
for i in range(150000):
    table[str(i)] = i * 2
ordered = sorted(table.items(), key=lambda item: item[1] % 977)
objects = time.perf_counter() - start

print(f"py-calls {calls * 1000:8.1f} ms")
print(f"py-dicts {objects * 1000:8.1f} ms")
