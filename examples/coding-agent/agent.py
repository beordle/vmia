"""Offline repair agent for a boundary error. Run only on the bundled task."""
import os
import time

from test_shipping import failures


def emit(message):
    print(message, flush=True)


session = os.urandom(12).hex()
emit(f"start {session}")
with open("shipping.py") as file:
    original = file.read()
failed = failures(original)
if not failed:
    raise RuntimeError("expected a failing regression test")
emit(f"failing subtotals {failed}")

# Search for a single comparison edit that satisfies all regression tests.
plans = []
for op in ("<", "<=", ">=", "==", "!="):
    candidate = original.replace(" > ", f" {op} ", 1)
    if not failures(candidate):
        plans.append(candidate)
patch, = plans
emit(f"proposed {patch.splitlines()[-1].strip()}")
while not os.path.exists("approved"):
    time.sleep(0.02)

# Do not overwrite a change made while approval was pending.
with open("shipping.py") as file:
    if file.read() != original:
        raise RuntimeError("checkout changed during review")
with open("shipping.new", "x") as file:
    file.write(patch)
os.replace("shipping.new", "shipping.py")
emit("applied")
with open("shipping.py") as file:
    if failures(file.read()):
        raise RuntimeError("regression tests failed after applying patch")

from shipping import shipping_cents

# Replay a stream of order batches until the host closes the stream.
# Each rotation exercises both sides of the price boundary.
batch = 0
while True:
    total = sum(shipping_cents((i + batch) % 10001) for i in range(10001))
    if total != 5000 * 599:
        raise RuntimeError("unexpected aggregate shipping fees")
    if batch == 0:
        emit(f"verified first batch {total}")
    batch += 1
    if os.path.exists("finish"):
        break

# Include the last partial batch in the final report after migration.
tail = [1200, 4999, 5000, 7100]
emit(f"final batch fees {sum(map(shipping_cents, tail))}")
emit(f"done {session}")
