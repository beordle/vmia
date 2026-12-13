# Resume a coding agent after review or during a test run

A shop promises free shipping at $50, but charges $5.99 on an order of
exactly $50. The Python [agent](agent.py) reproduces the failing order,
tries comparison edits against the [regression tests](task/test_shipping.py)
in memory and selects the only passing patch. After approval it updates
the file, reruns the tests and checks shipping fees on batches of orders.

The planner uses a deterministic search over operators. It needs no model,
credentials, downloads or external service. Only use the bundled trusted
task. The agent executes candidate Python code, including in the native
reference run.

## Try it

Use Linux x86-64 with system CPython 3.12 and `ldd`. From the repository
root, build the CLI with Zig 0.15.2 or pass an existing binary to `--vmia`.

```sh
sh runtime/tools/build_linux.sh dist/native
python3 examples/coding-agent/run.py checkpoint --review --vmia dist/native/vmia
python3 examples/coding-agent/run.py migrate --vmia dist/native/vmia
```

### Checkpoint and restore

When the proposal is ready, the driver runs `vmia snapshot --exit source`
and waits for the source process to exit. The checkout still contains the bug.
The proposed edit is a Python variable in the checkpoint.

```text
failing subtotals [5000]
proposed return 0 if subtotal >= 5000 else 599
Source stopped. Approve and restore? [y/N]
```

Enter `y` to approve. The driver creates an approval file and runs
`vmia restore` with the same mounts. The first event on the target should
be `applied`. Declining discards the temporary checkout and snapshot.
Omit `--review` for automatic approval of the bundled task.

### Live migration

The driver preapproves the edit. While the agent audits orders, the driver
runs `vmia snapshot --exit source tcp://127.0.0.1:PORT`. The source guest
stops, but its page server stays up. The target uses `vmia restore --lazy`
to fetch pages over TCP as needed. It finishes the stream and reports
`final batch fees 1198` without applying the edit again.

This exercises post-copy between local instances sharing a checkout.
It does not measure downtime or test a second physical host. Keep the
listener on loopback on a trusted machine. The filesystem and workspace
must remain available across restore. The driver uses a temporary read-only
Python root, a writable task copy, a private VMIA home and denied guest
egress. Temporary files are removed when the driver exits normally.

## Repeat the CI check

```sh
python3 examples/coding-agent/run.py all --vmia dist/native/vmia
```

The driver first runs the task uninterrupted with native Python in a
separate directory. For each interruption it checks the exact pause point,
matches the session ID across the split, and compares the ordered events
and patched file with the native result. Expect both
`coding-agent checkpoint: PASS` and `coding-agent migrate: PASS`.
Linux x86-64 release preflight runs
this command against the extracted archive. Check L runs it on the local build.
