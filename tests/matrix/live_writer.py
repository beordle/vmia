"""In-guest check of one description's cursor, contents and Python state."""
import os
import select
import time

# A watch is relinked only once all of the restored descriptors exist.
event = os.eventfd(0, os.EFD_NONBLOCK)
with select.epoll() as poller, open("/work.log", "xb+", buffering=0) as stream:
    poller.register(event, select.EPOLLIN)
    for i in range(1, 61):
        os.eventfd_write(event, i)
        assert poller.poll(0) == [(event, select.EPOLLIN)]
        assert os.eventfd_read(event) == i
        assert stream.tell() == 4 * (i - 1)
        assert stream.write(i.to_bytes(4, "little")) == 4
        os.fsync(stream.fileno())
        print(i, flush=True)
        time.sleep(0.15)
    stream.seek(0)
    assert stream.read() == b"".join(i.to_bytes(4, "little") for i in range(1, 61))
    print("VERIFIED", flush=True)
os.close(event)
