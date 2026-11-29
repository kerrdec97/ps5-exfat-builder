"""Print GitHub annotations for failed tests: every failing test and its lines.

usage: python3 annotate-failures.py <ctest output> <ctest --rerun-failed output>

GitHub keeps ten annotations per step and shows job summaries only to signed-in
users, so the lines are packed into at most nine multi-line annotations
(%0A is a line break in an annotation), which anyone can read through
api.github.com/repos/<owner>/<repo>/check-runs/<job id>/annotations.
"""
import re
import sys

FAILED = re.compile(r"\*\*\*(Failed|Timeout|Exception|Not Run)")
DETAIL = re.compile(r"^(FAIL!|XPASS|   Loc:|   Actual|   Expected|QFATAL)|Segmentation|Subprocess aborted")


def read(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.read().splitlines()
    except OSError:
        return []


def main(summary_path, failed_path):
    lines = [re.sub(r"^ *\d+/\d+ ", "", l) for l in read(summary_path) if FAILED.search(l)]
    lines += [l[:300] for l in read(failed_path) if DETAIL.search(l)]
    chunks, chunk = [], ""
    for line in lines:
        line = line.replace("%", "%25").replace("\r", "")
        if chunk and len(chunk) + len(line) > 3500:
            chunks.append(chunk)
            chunk = ""
        chunk += line + "%0A"
    if chunk:
        chunks.append(chunk)
    for c in chunks[:9]:
        print("::error::" + c)


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
