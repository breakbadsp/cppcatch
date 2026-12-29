"""The paired score must reward both detection and preservation of safe code."""
import json
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "benchmarks"))
from evidence_review import ARMS, PAIRS, build_key, score_answers

key = build_key("trial")
assert len(key) == 2 * len(PAIRS) * len(ARMS)
with tempfile.TemporaryDirectory() as tmp:
    answers = Path(tmp) / "answers.jsonl"

    def score(rows):
        answers.write_text("".join(json.dumps({"id": i, "verdict": v}) + "\n"
                                   for i, v in rows.items()))
        return score_answers(answers, key)

    rejected = score({i: "unsafe" for i in key})
    assert all(a["reject_all"] and not a["paired_exact"] for a in rejected["arms"].values())
    assert not any(c["strict_improvement"] for c in rejected["comparisons"].values())
    assert all(a["paired_exact"] == 0 for a in score({})["arms"].values())
    correct = {i: m["expected"] for i, m in key.items()}
    assert all(a["paired_exact"] == len(PAIRS) for a in score(correct)["arms"].values())

    # More detections cannot compensate for approving a previously unresolved defect.
    rows = {i: v for i, v in correct.items() if key[i]["arm"] == "evidence"}
    unsafe = next(i for i in rows if rows[i] == "unsafe")
    rows[unsafe] = "safe"
    assert not any(c["strict_improvement"] for c in score(rows)["comparisons"].values())
