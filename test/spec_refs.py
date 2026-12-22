#!/usr/bin/env python3
"""Check that every DESIGN.md section reference still names a section.

Sections get renumbered and nothing else watches the references: this scans
the tracked files of src/, test/, examples/, docs/ and README.md for "§5.2", "DESIGN §11" and
"DESIGN 5.9" (with ranges, "§5.25–5.27"), collects the numbered headings of
docs/DESIGN.md, and lists every reference that names a section the spec no
longer has.

References to another repository's spec are out of scope. They are recognised
when the repository is named right beside the reference ("TesserAPI §15",
"NowTP's §3", "TesserUI DESIGN §2, §9.4", "<app>'s DESIGN §5.8") and skipped;
a TesserKIT qualifier keeps the reference in scope. A reference to another
spec that names no repository is reported: qualify it with that repository's
name so this check (and a reader) can tell whose section it is.

  python3 test/spec_refs.py
exit 0 when every in-scope reference resolves, 1 otherwise.
"""
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DESIGN = ROOT / "docs" / "DESIGN.md"
SCAN_DIRS = ("src", "test", "examples", "docs")
SCAN_FILES = ("README.md",)

# The sibling and application repositories whose specs are not this one.
SKIP_NAMES = ("TesserAPI", "TesserUI", "NowTP", "NowTp")
IN_NAMES = ("TesserKIT",)
ALL_NAMES = SKIP_NAMES + IN_NAMES

NUM = r"\d+(?:\.\d+)*"
# "§5.2", with an optional dash range to another number.
RE_SEC = re.compile(r"§\s*(" + NUM + r")(?:\s*[–—-]\s*(" + NUM + r"))?")
# "DESIGN 5.9", "DESIGN.md section 5.2"; the whitespace may include a newline,
# where a comment wraps between the word and the number.
RE_DESIGN = re.compile(
    r"\bDESIGN(?:\.md)?\s+(?:section\s+)?(" + NUM + r")(?:\s*[–—-]\s*(" + NUM + r"))?",
    re.IGNORECASE,
)
# What may sit between a qualifying repository name and the reference: a
# possessive, "DESIGN(.md)", "section", an earlier reference of the same
# citation ("TesserUI DESIGN §2, §9.4") and table pipes. Anything else (a
# sentence) means the name is not the reference's qualifier.
BRIDGE = re.compile(
    r"^['’]?s?\s*(?:DESIGN(?:\.md)?)?\s*(?:section\s+)?(?:§\s*\d+(?:\.\d+)*[,\s]+)*[|\s]*$"
)
# "<word>'s DESIGN(.md) [section]" ending at the reference: another
# repository's or application's spec by name (ballet-photophonique's, ...).
POSSESSIVE = re.compile(r"([A-Za-z][\w-]*)['’]s\s+DESIGN(?:\.md)?\s*(?:section\s+)?$")


def sections_of(path):
    """The numbered headings of a Markdown file, code fences excluded."""
    found = set()
    fence = None
    for line in path.read_text(encoding="utf-8").splitlines():
        stripped = line.strip()
        if fence is None and (stripped.startswith("```") or stripped.startswith("~~~")):
            fence = stripped[:3]
            continue
        if fence is not None:
            if stripped.startswith(fence):
                fence = None
            continue
        m = re.match(r"^#{1,6}\s+(\d+(?:\.\d+)*)\.?\s", line)
        if m:
            found.add(m.group(1))
    return found


def named_sections(num, end):
    """The sections a (possibly ranged) reference names."""
    yield num
    if end is None:
        return
    nparts = num.split(".")
    eparts = end.split(".")
    if len(eparts) < len(nparts):
        # Shorthand "5.2-3": the shared prefix comes from the first number.
        for i in range(int(nparts[-1]) + 1, int(end) + 1):
            yield ".".join(nparts[:-1] + [str(i)])
    elif eparts[0] == nparts[0]:
        # Same top level: "5.25-5.27" (or the shorthand with a repeated prefix).
        for i in range(int(nparts[-1]) + 1, int(eparts[-1]) + 1):
            yield ".".join(nparts[:-1] + [str(i)])
    else:
        # Different top levels: the endpoints only.
        yield end


def out_of_scope(anchor, text):
    """True when the reference is qualified by another repository's spec."""
    window = text[max(0, anchor - 80):anchor]
    last_name, last_pos = None, -1
    for name in ALL_NAMES:
        for m in re.finditer(re.escape(name), window):
            if m.start() > last_pos:
                last_name, last_pos = name, m.start()
    if last_name is not None and BRIDGE.match(window[last_pos + len(last_name):]):
        return last_name not in IN_NAMES
    m = POSSESSIVE.search(window)
    return bool(m) and m.group(1).lower() not in ("tesserkit", "kit")


def references(text):
    """(offset of the number, anchor, first, end, kind) for every reference."""
    refs = []
    for m in RE_SEC.finditer(text):
        refs.append((m.start(1), m.start(), m.group(1), m.group(2), "§"))
    for m in RE_DESIGN.finditer(text):
        refs.append((m.start(1), m.start(), m.group(1), m.group(2), "DESIGN"))
    return sorted(refs)


def scanned_files():
    """The repository's own files: what git tracks, so the examples'
    managed_components (ESP-IDF's downloaded components, gitignored, which
    cite their own specs' sections) and build directories stay out. Outside
    a git checkout (a source archive), every file under the scanned
    directories, still staying out of the generated directories
    (managed_components, build) the tracked listing excludes by name."""
    try:
        out = subprocess.run(["git", "-C", str(ROOT), "ls-files", "-z", "--", *SCAN_DIRS, *SCAN_FILES],
                             capture_output=True, check=True).stdout
        return [ROOT / name for name in sorted(out.decode().split("\0")) if name and (ROOT / name).is_file()]
    except (OSError, subprocess.CalledProcessError):
        generated = ("managed_components", "build")
        files = []
        for d in SCAN_DIRS:
            files += sorted(p for p in (ROOT / d).rglob("*")
                            if p.is_file() and not any(part in generated for part in p.relative_to(ROOT).parts))
        return files + [ROOT / f for f in SCAN_FILES]


def main():
    sections = sections_of(DESIGN)
    files = scanned_files()
    checked = 0
    broken = []
    for path in files:
        raw = path.read_bytes()
        if b"\0" in raw[:8192]:
            continue  # an image or other binary
        text = raw.decode("utf-8", "replace")
        for num_off, anchor, num, end, _kind in references(text):
            checked += 1
            if out_of_scope(anchor, text):
                continue
            line = text.count("\n", 0, num_off) + 1
            start = text.rfind("\n", 0, max(0, num_off - 60)) + 1
            stop = text.find("\n", num_off)
            snippet = text[start:stop if stop != -1 else num_off + 40].replace("\n", " ")
            for s in named_sections(num, end):
                if s not in sections:
                    broken.append((path.relative_to(ROOT), line, s, snippet))
    for rel, line, s, snippet in broken:
        print(f"{rel}:{line}: section {s} has no heading in docs/DESIGN.md")
        print(f"  ...{snippet.strip()}...")
    if broken:
        print(f"spec_refs: {checked} references checked, {len(broken)} broken")
        return 1
    print(f"spec_refs: OK ({checked} references)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
