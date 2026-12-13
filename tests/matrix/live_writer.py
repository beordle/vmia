"""In-guest check of one description's cursor, contents and Python state."""
import os
import time

with open("/work.log", "xb+", buffering=0) as stream:
    for i in range(1, 61):
        assert stream.tell() == 4 * (i - 1)
        assert stream.write(i.to_bytes(4, "little")) == 4
        os.fsync(stream.fileno())
        print(i, flush=True)
        time.sleep(0.15)
    stream.seek(0)
    assert stream.read() == b"".join(i.to_bytes(4, "little") for i in range(1, 61))
    print("VERIFIED", flush=True)
