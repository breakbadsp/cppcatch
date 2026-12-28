"""An append during preprocessing must not change the buffer being lexed."""
import errno
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

with tempfile.TemporaryDirectory() as temp:
    folder = Path(temp)
    path = folder / 'input.cpp'
    wait = folder / 'pause.h'
    # Block at a real include after Clang opens the large main file. Closing
    # the writer lets Clang continue only after we have changed its input.
    os.mkfifo(wait)
    path.write_text('#include "pause.h"\n' + ' ' * 38000 + 'int Original() { return 1; }\n')
    process = subprocess.Popen([sys.argv[1], '--json', path, '--', '-std=c++20'],
                               text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        deadline = time.monotonic() + 5
        while process.poll() is None and time.monotonic() < deadline:
            try:
                marker = os.open(wait, os.O_WRONLY | os.O_NONBLOCK)
            except OSError as e:
                if e.errno != errno.ENXIO:
                    raise
                time.sleep(0.01)
                continue
            with os.fdopen(marker, 'w'), path.open('ab') as f:
                f.write(b'int Appended() { return 2; }\n')
            break
        else:
            raise AssertionError('parser did not reach the include')
        stdout, stderr = process.communicate(timeout=10)
        assert process.returncode == 0, (process.returncode, stderr[:500])
        assert [row["name"] for row in json.loads(stdout)["functions"]] == ["Original"]
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()
