"""Optional Linux smoke test. Supply a binary and a folder of existing source trees.

Tested with michaelforney/samurai b37524d, leethomason/tinyxml2 8224e42,
and google/double-conversion 68baaf3. No downloads or configuration.
"""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

binary, root = (Path(arg).resolve() for arg in sys.argv[1:])


def inventory(folder):
    return {p: hashlib.sha256(p.read_bytes()).digest()
            for p in folder.rglob("*") if ".git" not in p.parts and p.is_file() and not p.is_symlink()}


def check(path, selector, sources, system, incomplete):
    folder = path if path.is_dir() else path.parent
    before = inventory(folder)
    args = [binary, "--project", path]
    config = subprocess.run([*args, "--show-config"], capture_output=True, text=True, timeout=30)
    assert config.returncode == (2 if incomplete else 0), config.stderr
    discovered = json.loads(config.stdout)
    assert discovered["system"] == system and discovered["incomplete"] == incomplete
    assert {Path(f["file"]).resolve() for f in discovered["files"]} == set(sources), discovered
    with TemporaryDirectory() as tmp:
        log = Path(tmp) / "trace"
        result = subprocess.run(["strace", "-fq", "-e", "trace=execve,execveat,openat", "-o", log,
                                 *args, "--evidence", "--focus=" + selector], capture_output=True,
                                text=True, timeout=90)
        trace = log.read_text()
        assert trace.count("execve") == 1 and not any(
            mode in trace for mode in ("O_CREAT", "O_RDWR", "O_WRONLY"))
    assert before == inventory(folder)
    assert result.returncode == config.returncode, result.stderr
    doc = json.loads(result.stdout)
    assert not doc["parse_error"] and doc["functions"], result.stderr
    assert doc["project"]["warnings"] == discovered["warnings"]
    print(folder.name, system, discovered["source_count"], "inputs parsed,",
          len(discovered["warnings"]), "configuration warnings")


samurai = root / "samurai"
tiny = root / "tinyxml2"
conversion = root / "double-conversion"
check(samurai, "usage", samurai.glob("*.c"), "make", False)
check(tiny / "Makefile", "tinyxml2::XMLDocument::ErrorIDToName",
      [tiny / "tinyxml2.cpp", tiny / "xmltest.cpp"], "make", False)
check(tiny, "tinyxml2::XMLDocument::ErrorIDToName", [tiny / "tinyxml2.cpp"], "cmake", True)
check(conversion, "double_conversion::Bignum::AssignUInt16",
      (conversion / "double-conversion").glob("*.cc"), "cmake", True)
