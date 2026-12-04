import hashlib
import json
import math
import os
import sqlite3
import ssl
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path


def parse_csv():
    import _csv

    return next(_csv.reader(["40,2"]))


assert os.uname().sysname == "Linux"
json_source = Path(json.__file__)
assert json_source.name in os.listdir(json_source.parent)
assert json_source.read_bytes()
assert len(os.urandom(32)) == 32
assert hashlib.sha256(b"42").hexdigest() == (
    "73475cb40a568e8da8a045ced110137e159f890ac4da883b6b17dc651b3a8049"
)
assert ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT).check_hostname
with sqlite3.connect(":memory:") as connection:
    assert connection.execute("select 40 + 2").fetchone() == (42,)
with ThreadPoolExecutor(max_workers=2) as executor:
    assert list(executor.map(math.isqrt, (1600, 4))) == [40, 2]
    assert executor.submit(parse_csv).result() == ["40", "2"]
print(json.dumps({"answer": 42}))
