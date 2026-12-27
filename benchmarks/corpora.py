"""Trusted local C++ inputs. Only cppcatch runs, never the programs being analyzed."""
from dataclasses import dataclass
from hashlib import file_digest
from pathlib import Path
import re
import subprocess
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
JULIET_SHA256 = "ada9d7e1c323d283446df3f55bdee0d00bda1fed786785fe98764d58688f38eb"
CWE = {"401": "CC006", "415": "CC003", "416": "CC001", "590": "CC004", "762": "CC005"}
BOUNDS_CWE = {"121", "122", "124", "126", "127"}


@dataclass
class Case:
    group: str
    name: str
    source: Path
    flags: tuple = ("--", "-std=c++20")
    # (first line, last line, expected rule or 'ok', function). Empty means unlabelled.
    labels: tuple = ()
    target: str = ""
    revision: str = ""
    # More source files of the same program, analyzed together with this one.
    companions: tuple = ()


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def fixture_labels(path):
    lines = path.read_text().splitlines()
    labels = []
    for end, row in enumerate(lines, 1):
        match = re.search(r"} // (CC\d{3}|ok|(?:partial|skipped):.+)$", row)
        if not match:
            continue
        indent = len(row) - len(row.lstrip())
        for start in range(end - 1, 0, -1):
            declaration = lines[start - 1]
            if "(" in declaration and len(declaration) - len(declaration.lstrip()) == indent:
                labels.append((start, end, match[1], declaration.strip()))
                break
        else:
            raise ValueError(f"unmatched annotation at {path}:{end}")
    if not labels:
        raise ValueError(f"no labels in {path}")
    return tuple(labels)


def fixtures(group="fixtures"):
    source = ROOT / "tests" / ("cases.cpp" if group == "fixtures" else group + ".cpp")
    yield Case(group, source.name, source, labels=fixture_labels(source),
               target="CC010" if group == "races" else "")


def juliet_target(filename, wide):
    match = re.fullmatch(r"CWE(\d+)_.*_(01|31|32|34|42)\.cpp", filename)
    if not match:
        return None
    cwe, variant = match.groups()
    if variant == "01" and wide and cwe in BOUNDS_CWE:
        return "CC009"
    if wide or variant == "01":
        return CWE.get(cwe)
    return None


def juliet(archive, directory, *, wide=False, linked=False):
    if digest(archive) != JULIET_SHA256:
        raise ValueError("Expected the original NIST Juliet C/C++ 1.3 archive")
    directory.mkdir()
    with ZipFile(archive) as suite:
        for name in suite.namelist():
            if name.startswith("C/testcasesupport/") and name.endswith(".h"):
                (directory / Path(name).name).write_bytes(suite.read(name))
        support = directory / "io.c"
        if linked:
            support.write_bytes(suite.read("C/testcasesupport/io.c"))
        for name in sorted(suite.namelist()):
            filename = Path(name).name
            target = juliet_target(filename, wide)
            if not target:
                continue
            source = directory / filename
            source.write_bytes(suite.read(name))
            labels = []
            lines = source.read_text().splitlines()
            for start, row in enumerate(lines, 1):
                fn = re.fullmatch(r"(?:static )?void (bad|goodG2B|goodB2G)\(\)", row)
                if fn:
                    end = next(i for i in range(start + 1, len(lines)+1) if lines[i-1] == "}")
                    want = target if fn[1] == "bad" else "ok"
                    labels.append((start, end, want, fn[1]))
            if not labels or labels[0][2] == "ok" or len(labels) < 2:
                raise ValueError(f"unexpected Juliet labels in {filename}")
            group = "juliet-linked" if linked else "juliet-wide" if wide else "juliet"
            yield Case(group, filename, source, companions=(support,) if linked else (),
                       flags=("--",) if linked else ("--", "-std=c++20"),
                       labels=tuple(labels), target=target,
                       revision=JULIET_SHA256)


def git(repo, *args):
    return subprocess.run(["git", "-C", repo, *args], capture_output=True, check=True,
                          timeout=20).stdout


def revision(repo):
    head = git(repo, "rev-parse", "HEAD").decode().strip()
    return head + ("+dirty" if git(repo, "status", "--porcelain") else "")


def projects(root):
    for repo, files in [
        ("triangulator", ["examples/buggy-workload/buggy_workload.cpp"]),
        ("sp", ["experiments/main.cpp", "experiments/OptiverOrderBook.cpp", "sp/cmn.cpp"]),
    ]:
        folder = root / repo
        for file in files:
            yield Case(repo, file, folder / file,
                       ("--", "-std=c++23", "-I" + str(root / "sp/sp"), "-include", "unistd.h"),
                       revision=revision(folder))


def compatibility(root):
    mex = root / "modern_exchng_cpp"
    yield Case("modern-exchange", "src/book.cpp", mex / "src/book.cpp",
               ("--", "-std=c++2c"), revision=revision(mex))


def history(root, directory):
    repo = root / "sp"
    for fix, source, entry in [
        ("53a20bf595aa24747e35c35f18e3fb5d1f1179c5", "string", "string& operator+="),
        ("ba0eb8b9654c246b38591f4b85a4ff858ff36e2c", "owning_ptr", "void History()"),
    ]:
        for version, rev, expected in [("before", fix + "^", "CC006"), ("after", fix, "ok")]:
            name = f"{source}-{version}"
            folder = directory / name
            folder.mkdir()
            content = git(repo, "show", rev + ":sp/" + source + ".hpp")
            if source == "string":
                (folder / "owning_ptr.hpp").write_bytes(git(repo, "show", rev + ":sp/owning_ptr.hpp"))
            else:
                content += b"\nvoid History(){sp::owning_ptr<int> p(new int{3});}\n"
            path = folder / (name + ".cpp")
            path.write_bytes(content)
            lines = content.decode().splitlines()
            start = next(i for i, line in enumerate(lines, 1) if entry in line)
            end = start if source == "owning_ptr" else lines.index("    }", start) + 1
            yield Case("history", name, path, labels=((start, end, expected, entry),),
                       target="CC006", revision=git(repo, "rev-parse", rev).decode().strip())
